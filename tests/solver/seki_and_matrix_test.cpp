#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include <gtest/gtest.h>

#include "common/zobrist.hpp"
#include "framing/tsumego_framer.hpp"
#include "solver/seki_checker.hpp"
#include "solver/status_classifier.hpp"
#include "topology/topology_analyzer.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"

namespace tsumego::v1 {
namespace {

constexpr Coord Pt(uint8_t row, uint8_t col) noexcept {
    return Coord{row, col};
}

constexpr MoveOrPass Mv(uint8_t row, uint8_t col) noexcept {
    return MoveOrPass::from_coord(Pt(row, col));
}

void PlaceB(BoardState& board, uint8_t row, uint8_t col) {
    board.black_stones.set(Pt(row, col));
}

void PlaceW(BoardState& board, uint8_t row, uint8_t col) {
    board.white_stones.set(Pt(row, col));
}

ProbeSampleEvidence MakeProbeEvidence(
    ProbeVariant variant,
    uint32_t visits,
    const std::array<float, kBoardIntersections>& ownership,
    std::vector<MoveOrPass> pv = {}) {
    ProbeSampleEvidence ev;
    ev.probe = variant;
    ev.visits = visits;
    ev.requested_max_visits = visits;
    ev.ownership_defender = ownership;
    ev.pv = std::move(pv);
    return ev;
}

std::array<float, kBoardIntersections> MakeZeroOwnership() {
    std::array<float, kBoardIntersections> own{};
    own.fill(0.0f);
    return own;
}

// Clean corner seki after candidate_move = Mv(0, 2):
// D = {(0,1),(0,2),(1,0),(1,1)} has private 1-pt eye (0,0) and shared dame (1,2).
// A = {(0,3),(0,5),(1,3),(1,4),(1,5),(2,0),(2,1),(2,2),(2,3)} has private 1-pt eye (0,4) and shared dame (1,2).
// Outer B seals A from outside.
TsumegoProblem BuildCleanCornerSekiProblem() {
    TsumegoProblem problem;
    problem.to_play = Color::kBlack;
    problem.polarity = ProblemPolarity::kLive;
    problem.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    problem.target_coord = Pt(0, 1);

    BoardState& b = problem.initial_board;
    // Target D before connecting (0,2)
    PlaceB(b, 0, 1);
    PlaceB(b, 1, 0);
    PlaceB(b, 1, 1);

    // Inner attacker chain A
    PlaceW(b, 0, 3);
    PlaceW(b, 0, 5);
    PlaceW(b, 1, 3);
    PlaceW(b, 1, 4);
    PlaceW(b, 1, 5);
    PlaceW(b, 2, 0);
    PlaceW(b, 2, 1);
    PlaceW(b, 2, 2);
    PlaceW(b, 2, 3);

    // Outer sealing B (disconnected from target D; has exterior liberties)
    PlaceB(b, 0, 6);
    PlaceB(b, 1, 6);
    PlaceB(b, 2, 4);
    PlaceB(b, 2, 5);
    PlaceB(b, 2, 6);
    PlaceB(b, 3, 0);
    PlaceB(b, 3, 1);
    PlaceB(b, 3, 2);
    PlaceB(b, 3, 3);
    PlaceB(b, 3, 4);
    PlaceB(b, 3, 5);

    return problem;
}

std::array<float, kBoardIntersections> BuildCleanSekiOwnership(
    float target_val,
    float attacker_inner_val,
    float dame_val) {
    auto own = MakeZeroOwnership();
    for (const Coord c : {Pt(0, 1), Pt(0, 2), Pt(1, 0), Pt(1, 1)}) {
        own[MoveOrPass::from_coord(c).index] = target_val;
    }
    for (const Coord c : {Pt(0, 3), Pt(0, 5), Pt(1, 3), Pt(1, 4), Pt(1, 5),
                          Pt(2, 0), Pt(2, 1), Pt(2, 2), Pt(2, 3)}) {
        own[MoveOrPass::from_coord(c).index] = attacker_inner_val;
    }
    own[Mv(1, 2).index] = dame_val;
    return own;
}

// Position where Black candidate move (0,2) + White (3,7) + Black (0,4) forms TWO true eyes
// at (0,0) and (0,3) (Benson pass-alive after 3 plies, NOT 1-ply rule proven at root),
// while touching non-Benson attacker chain A at shared dame (1,5).
TsumegoProblem BuildTwoEyeWithSharedDameProblem() {
    TsumegoProblem problem;
    problem.to_play = Color::kBlack;
    problem.polarity = ProblemPolarity::kLive;
    problem.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    problem.target_coord = Pt(1, 0);

    BoardState& b = problem.initial_board;
    PlaceB(b, 0, 1);
    PlaceB(b, 1, 0);
    PlaceB(b, 1, 1);
    PlaceB(b, 1, 2);
    PlaceB(b, 1, 3);
    PlaceB(b, 1, 4);

    PlaceW(b, 0, 6);
    PlaceW(b, 1, 6);
    PlaceW(b, 2, 0);
    PlaceW(b, 2, 1);
    PlaceW(b, 2, 2);
    PlaceW(b, 2, 3);
    PlaceW(b, 2, 4);
    PlaceW(b, 2, 5);
    PlaceW(b, 2, 6);

    return problem;
}

TsumegoProblem BuildSimpleCornerProblemForMatrixTests() {
    TsumegoProblem problem;
    problem.to_play = Color::kBlack;
    problem.polarity = ProblemPolarity::kLive;
    problem.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    problem.target_coord = Pt(0, 1);

    BoardState& b = problem.initial_board;
    PlaceB(b, 0, 1);
    PlaceB(b, 1, 0);
    PlaceB(b, 1, 1);
    PlaceW(b, 0, 3);
    PlaceW(b, 1, 3);
    PlaceW(b, 2, 0);
    PlaceW(b, 2, 1);
    PlaceW(b, 2, 2);
    return problem;
}

// Genuine single-ko position:
// Target D = {(0,1),(1,0),(1,1),(1,2)} (B, eye at (0,0)), plus single B ko stone at (0,3).
// White candidate_move = Mv(0, 2) captures B(0,3), setting simple_ko_point = Pt(0, 3).
TsumegoProblem BuildGenuineSingleKoProblem() {
    TsumegoProblem problem;
    problem.to_play = Color::kWhite;
    problem.polarity = ProblemPolarity::kKill;
    problem.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    problem.target_coord = Pt(0, 1);

    BoardState& b = problem.initial_board;
    PlaceB(b, 0, 1);
    PlaceB(b, 1, 0);
    PlaceB(b, 1, 1);
    PlaceB(b, 1, 2);
    PlaceB(b, 0, 3); // Single ko stone in atari at (0,2)

    PlaceW(b, 0, 4);
    PlaceW(b, 0, 6);
    PlaceW(b, 1, 3);
    PlaceW(b, 1, 4);
    PlaceW(b, 1, 5);
    PlaceW(b, 1, 6);
    PlaceW(b, 2, 0);
    PlaceW(b, 2, 1);
    PlaceW(b, 2, 2);

    return problem;
}

TEST(SekiAndMatrixTest, SekiCase1_DameNeutralityOwnershipAloneDoesNotClassifySeki) {
    TsumegoProblem problem = BuildCleanCornerSekiProblem();
    problem.initial_board.black_stones.reset(Pt(3, 5));
    problem.initial_board.white_stones.set(Pt(1, 5));
    problem.initial_board.black_stones.reset(Pt(2, 4));
    problem.initial_board.black_stones.reset(Pt(3, 4));

    const auto ctx = AnalyzeProblemF1(problem);
    ASSERT_TRUE(ctx.has_value());

    const auto own = BuildCleanSekiOwnership(/*target=*/0.88f, /*attacker_inner=*/-0.85f, /*dame=*/0.05f);
    StatusClassificationInput in;
    in.problem = &problem;
    in.ctx = &(*ctx);
    in.resolved_polarity = ctx->target.resolved_polarity;
    in.candidate_move = Mv(0, 2);
    in.pv = {Mv(0, 2)};
    in.tier2_settled = true;
    in.critical_replies_verified = true;
    in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own);
    in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own);

    const StatusClassificationResult res = ClassifyCandidateStatus(in);
    ASSERT_TRUE(res.seki_check_result.has_value());
    EXPECT_EQ(*res.seki_check_result, SekiCheckResult::kIndeterminate);
    EXPECT_NE(res.status, LifeStatus::kSeki);
    EXPECT_EQ(res.status, LifeStatus::kUnknown);
    EXPECT_EQ(res.evidence_level, EvidenceLevel::kUnresolved);
    EXPECT_FALSE(res.seki_check_reason.empty());
}

TEST(SekiAndMatrixTest, SekiCase2_PairedCleanSekiVsArtificialOutOfRoiHistoryAndUnsettled) {
    const TsumegoProblem problem = BuildCleanCornerSekiProblem();
    const auto ctx = AnalyzeProblemF1(problem);
    ASSERT_TRUE(ctx.has_value());

    const auto own = BuildCleanSekiOwnership(/*target=*/0.88f, /*attacker_inner=*/-0.84f, /*dame=*/0.08f);

    StatusClassificationInput base;
    base.problem = &problem;
    base.ctx = &(*ctx);
    base.resolved_polarity = ctx->target.resolved_polarity;
    base.candidate_move = Mv(0, 2);
    base.pv = {Mv(0, 2)};
    base.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own);
    base.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own);
    base.tier2_settled = true;
    base.critical_replies_verified = true;

    // Positive control: clean unframed seki with verified PV, verified replies, settled Tier-2 -> kSeki.
    const StatusClassificationResult clean_res = ClassifyCandidateStatus(base);
    ASSERT_TRUE(clean_res.seki_check_result.has_value());
    EXPECT_EQ(*clean_res.seki_check_result, SekiCheckResult::kLikelySeki);
    EXPECT_EQ(clean_res.status, LifeStatus::kSeki);
    EXPECT_EQ(clean_res.evidence_level, EvidenceLevel::kEngineEstimated);
    EXPECT_FALSE(clean_res.seki_check_reason.empty());

    // Negative (P1): Empty PV on triggered seki must NEVER synthesize candidate_move -> kIndeterminate / kUnknown.
    {
        StatusClassificationInput empty_pv = base;
        empty_pv.pv.clear();
        const StatusClassificationResult res = ClassifyCandidateStatus(empty_pv);
        ASSERT_TRUE(res.seki_check_result.has_value());
        EXPECT_EQ(*res.seki_check_result, SekiCheckResult::kIndeterminate);
        EXPECT_EQ(res.status, LifeStatus::kUnknown);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(res.seki_check_reason, "triggered:missing_verified_pv");
    }

    // Negative (P1): Default StatusClassificationInput has tier2_settled=false & critical_replies_verified=false.
    {
        StatusClassificationInput defaults_input;
        defaults_input.problem = &problem;
        defaults_input.ctx = &(*ctx);
        defaults_input.resolved_polarity = ctx->target.resolved_polarity;
        defaults_input.candidate_move = Mv(0, 2);
        defaults_input.pv = {Mv(0, 2)};
        defaults_input.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own);
        defaults_input.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own);
        const StatusClassificationResult res = ClassifyCandidateStatus(defaults_input);
        ASSERT_TRUE(res.seki_check_result.has_value());
        EXPECT_EQ(*res.seki_check_result, SekiCheckResult::kIndeterminate);
        EXPECT_EQ(res.status, LifeStatus::kUnknown);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kUnresolved);
    }

    // Negative 1: Artificial probe move inside PV -> kIndeterminate / kUnresolved.
    {
        SekiCheckInput seki_in;
        seki_in.ctx = &(*ctx);
        seki_in.framed_pv = base.pv;
        seki_in.artificial_probe_moves = SinglePointMask(Pt(0, 2));
        seki_in.tier2_settled = true;
        seki_in.critical_replies_verified = true;
        const SekiCheckOutcome out = CheckSekiStructure(seki_in);
        EXPECT_EQ(out.result, SekiCheckResult::kIndeterminate);
        EXPECT_EQ(out.evidence_level, EvidenceLevel::kUnresolved);
    }

    // Negative 2: Out-of-ROI move inside PV -> kIndeterminate.
    {
        BitMask361 small_roi;
        small_roi.set(Pt(0, 1));
        SekiCheckInput seki_in;
        seki_in.ctx = &(*ctx);
        seki_in.framed_pv = base.pv;
        seki_in.roi_mask = small_roi;
        seki_in.has_valid_roi = true;
        seki_in.tier2_settled = true;
        seki_in.critical_replies_verified = true;
        const SekiCheckOutcome out = CheckSekiStructure(seki_in);
        EXPECT_EQ(out.result, SekiCheckResult::kIndeterminate);
        EXPECT_EQ(out.evidence_level, EvidenceLevel::kUnresolved);
    }

    // Negative 3: Unframed history / legality conflict along PV -> kIndeterminate.
    {
        const std::vector<MoveOrPass> illegal_pv = {Mv(0, 2), Mv(0, 1)};
        SekiCheckInput seki_in;
        seki_in.ctx = &(*ctx);
        seki_in.framed_pv = illegal_pv;
        seki_in.tier2_settled = true;
        seki_in.critical_replies_verified = true;
        const SekiCheckOutcome out = CheckSekiStructure(seki_in);
        EXPECT_EQ(out.result, SekiCheckResult::kIndeterminate);
    }

    // Negative 4: Unverified critical replies or depth-limited Tier-2 -> kIndeterminate & kUnknown.
    {
        StatusClassificationInput unsettled = base;
        unsettled.critical_replies_verified = false;
        const StatusClassificationResult res = ClassifyCandidateStatus(unsettled);
        ASSERT_TRUE(res.seki_check_result.has_value());
        EXPECT_EQ(*res.seki_check_result, SekiCheckResult::kIndeterminate);
        EXPECT_EQ(res.status, LifeStatus::kUnknown);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kUnresolved);
    }
    {
        StatusClassificationInput depth_limited = base;
        depth_limited.tier2_stop_reason = Tier2BranchStopReason::kDepthLimit;
        const StatusClassificationResult res = ClassifyCandidateStatus(depth_limited);
        ASSERT_TRUE(res.seki_check_result.has_value());
        EXPECT_EQ(*res.seki_check_result, SekiCheckResult::kIndeterminate);
        EXPECT_EQ(res.status, LifeStatus::kUnknown);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kUnresolved);
    }
}

TEST(SekiAndMatrixTest, SekiCase3_TwoTrueEyesAndBensonAliveReturnNotSeki) {
    const TsumegoProblem problem = BuildTwoEyeWithSharedDameProblem();
    const auto ctx = AnalyzeProblemF1(problem);
    ASSERT_TRUE(ctx.has_value());

    const auto ply1 = EvaluateCandidateMoveProof(ctx->survival_tracker, Mv(0, 2));
    ASSERT_TRUE(ply1.has_value());
    EXPECT_FALSE(ply1->proven);

    auto own = MakeZeroOwnership();
    for (const Coord c : {Pt(0, 1), Pt(0, 2), Pt(1, 0), Pt(1, 1), Pt(1, 2), Pt(1, 3), Pt(1, 4)}) {
        own[MoveOrPass::from_coord(c).index] = 0.92f;
    }
    for (const Coord c : {Pt(0, 6), Pt(1, 6), Pt(2, 0), Pt(2, 1), Pt(2, 2),
                          Pt(2, 3), Pt(2, 4), Pt(2, 5), Pt(2, 6)}) {
        own[MoveOrPass::from_coord(c).index] = -0.82f;
    }
    own[Mv(1, 5).index] = 0.04f;

    StatusClassificationInput in;
    in.problem = &problem;
    in.ctx = &(*ctx);
    in.resolved_polarity = ctx->target.resolved_polarity;
    in.candidate_move = Mv(0, 2);
    in.pv = {Mv(0, 2), Mv(3, 7), Mv(0, 4)};
    in.tier2_settled = true;
    in.critical_replies_verified = true;
    in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own);
    in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own);

    const StatusClassificationResult res = ClassifyCandidateStatus(in);
    ASSERT_TRUE(res.seki_check_result.has_value());
    EXPECT_EQ(*res.seki_check_result, SekiCheckResult::kNotSeki);
    EXPECT_EQ(res.status, LifeStatus::kUnconditionalAlive);
    EXPECT_EQ(res.evidence_level, EvidenceLevel::kEngineEstimated);
    EXPECT_FALSE(res.seki_check_reason.empty());
}

TEST(SekiAndMatrixTest, DameFillSnapbackKoAndThrowInYieldIndeterminate) {
    // Subcase 0: CheckSekiStructure rejects empty framed_pv cleanly.
    {
        const TsumegoProblem problem = BuildCleanCornerSekiProblem();
        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        SekiCheckInput seki_in;
        seki_in.ctx = &(*ctx);
        seki_in.framed_pv = {};
        seki_in.tier2_settled = true;
        seki_in.critical_replies_verified = true;
        const SekiCheckOutcome out = CheckSekiStructure(seki_in);
        EXPECT_EQ(out.result, SekiCheckResult::kIndeterminate);
        EXPECT_EQ(out.reason, "missing_framed_pv");
    }

    // Subcase A: Snapback shape reached after legal move Mv(0, 6) sealing outer B -> kIndeterminate.
    {
        TsumegoProblem problem;
        problem.to_play = Color::kBlack;
        problem.polarity = ProblemPolarity::kLive;
        problem.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        problem.target_coord = Pt(0, 1);

        BoardState& b = problem.initial_board;
        PlaceB(b, 0, 1);
        PlaceB(b, 1, 0);
        PlaceB(b, 2, 0);
        PlaceB(b, 2, 1);
        PlaceB(b, 2, 2);
        PlaceB(b, 2, 3);
        PlaceB(b, 2, 4);
        PlaceB(b, 2, 5);
        PlaceB(b, 2, 6);
        PlaceB(b, 1, 6); // Mv(0, 6) finishes outer seal legally at step 0 of PV

        PlaceW(b, 0, 3);
        PlaceW(b, 0, 5);
        PlaceW(b, 1, 1);
        PlaceW(b, 1, 2);
        PlaceW(b, 1, 3);
        PlaceW(b, 1, 4);
        PlaceW(b, 1, 5);

        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        const std::vector<MoveOrPass> pv = {Mv(0, 6)};
        SekiCheckInput seki_in;
        seki_in.ctx = &(*ctx);
        seki_in.framed_pv = pv;
        seki_in.tier2_settled = true;
        seki_in.critical_replies_verified = true;
        const SekiCheckOutcome out = CheckSekiStructure(seki_in);
        EXPECT_EQ(out.result, SekiCheckResult::kIndeterminate);
        // Under chinese-ogs PSK, B(0,2) -> W(0,0) capturing 2 -> B(0,1) capturing W(0,0) restores
        // the exact root layout, so the snapback recapture is forbidden by positional superko.
        EXPECT_EQ(out.reason, "deadlock_probe_depends_on_superko");
    }

    // Subcase A2: True non-PSK 3-stone-capture snapback -> kIndeterminate ("shared_dame_capture_allows_snapback").
    {
        TsumegoProblem problem;
        problem.to_play = Color::kBlack;
        problem.polarity = ProblemPolarity::kLive;
        problem.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        problem.target_coord = Pt(0, 1);
        BoardState& b = problem.initial_board;
        // B target chain {(0,1),(1,1)} has liberties (0,0),(0,2),(1,0)? Make (1,0)=W? No,
        // wait: if (0,1) and (1,0) are connected B stones, W captures at (0,0) leaving (0,1),(1,0) empty
        // -> B recaptures W(0,0) at (0,1) leaving (1,0) empty (DIFFERENT board from root, NOT superko!).
        // Setup: B at (0,1),(1,0),(2,0..6),(1,6); W at (0,3),(0,5),(1,1..5). Wait, add B(1,0)?
        // Actually in Subcase A above, B(1,0) was connected to B(2,0..6). Instead put B(0,1),(0,0)?
        // Clean corner true snapback: B(0,1),(1,1) surrounded by W(0,3),(1,2),(2,1),(2,0),(0,5) and shared dame (0,2):
        // B fills (0,2) -> B{(0,1),(0,2),(1,1)} has 1 lib (0,0)? Make (1,0)=B? No, W(1,0) already blocks (1,0).
        // Wait: B(0,1),(1,1) has libs (0,0),(0,2). W(0,3),(1,2),(2,1),(2,0),(1,0),(0,5)...
        // Wait: W(0,0) capturing B{(0,1),(0,2),(1,1)} leaves W(0,0) with 2 libs (0,1),(1,0)! Need (1,0)=B!
        // Put B(1,0) with extra liberty? No, put B(2,0) sealing W(1,0) no wait: B(2,0),(2,1),(2,2) around W(1,0).
        // Easiest: B at (0,1) + (1,1), W at (1,0) in 1 liberty? No, B(0,0)=empty, B(1,0)=B(1,0) separate!
        // Actually B plays (0,2) -> B{(0,1),(0,2)} lib (0,0); W plays (0,0) capturing B{(0,1),(0,2)} and leaving W(0,0)
        // in 1 liberty (0,1), provided (1,0)=B (already true in Subcase A). To avoid repeating root, add a
        // *second* B stone (1,1) captured by W(0,0) at the same time — wait no, if (1,1)=B and (1,0)=W then (0,0)
        // has 2 libs (0,1),(1,0). Instead, give B(0,1) an extra stone at (0,0)? No:
        // Use a real non-PSK snapback: B target = (0,1),(0,2); shared dame = (0,3); W captures at (0,0).
        //   Row 0: . B B . W . W B
        //   Row 1: B W W W W W W B
        //   Row 2: B B B B B B B B
        // Check B{(0,1),(0,2)}: libs (0,0), (0,3). Shared dame with W: (0,3).
        // B fills (0,3) -> B{(0,1),(0,2),(0,3)} has 1 lib (0,0)!
        // W plays (0,0) -> captures B{(0,1),(0,2),(0,3)} (3 stones!), W(0,0) has 1 lib (0,1)!
        // B recaptures at (0,1) -> removes W(0,0), leaves B(0,1) and (0,2),(0,3) EMPTY (DIFFERENT from root!).
        PlaceB(b, 0, 1);
        PlaceB(b, 0, 2);
        PlaceB(b, 1, 0);
        PlaceB(b, 2, 0);
        PlaceB(b, 2, 1);
        PlaceB(b, 2, 2);
        PlaceB(b, 2, 3);
        PlaceB(b, 2, 4);
        PlaceB(b, 2, 5);
        PlaceB(b, 2, 6);
        PlaceB(b, 2, 7);
        PlaceB(b, 1, 7);
        PlaceW(b, 0, 4);
        PlaceW(b, 0, 6);
        PlaceW(b, 1, 1);
        PlaceW(b, 1, 2);
        PlaceW(b, 1, 3);
        PlaceW(b, 1, 4);
        PlaceW(b, 1, 5);
        PlaceW(b, 1, 6);
        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());
        const std::vector<MoveOrPass> pv = {Mv(0, 7)};
        SekiCheckInput seki_in;
        seki_in.ctx = &(*ctx);
        seki_in.framed_pv = pv;
        seki_in.tier2_settled = true;
        seki_in.critical_replies_verified = true;
        const SekiCheckOutcome out = CheckSekiStructure(seki_in);
        EXPECT_EQ(out.result, SekiCheckResult::kIndeterminate);
        EXPECT_EQ(out.reason, "shared_dame_capture_allows_snapback");
    }

    // Subcase B: Extra liberty makes dame fill non-atari -> kIndeterminate.
    {
        TsumegoProblem problem = BuildCleanCornerSekiProblem();
        problem.initial_board.white_stones.reset(Pt(2, 0));
        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        const std::vector<MoveOrPass> pv = {Mv(0, 2)};
        SekiCheckInput seki_in;
        seki_in.ctx = &(*ctx);
        seki_in.framed_pv = pv;
        seki_in.tier2_settled = true;
        seki_in.critical_replies_verified = true;
        const SekiCheckOutcome out = CheckSekiStructure(seki_in);
        EXPECT_EQ(out.result, SekiCheckResult::kIndeterminate);
        EXPECT_EQ(out.reason, "shared_dame_fill_not_atari");
    }

    // Subcase C: Black Mv(0, 3) captures W(0, 2) creating active simple_ko_point on boundary -> kIndeterminate.
    {
        TsumegoProblem problem;
        problem.to_play = Color::kBlack;
        problem.polarity = ProblemPolarity::kLive;
        problem.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        problem.target_coord = Pt(0, 1);

        BoardState& base = problem.initial_board;
        PlaceB(base, 0, 1);
        PlaceB(base, 1, 0);
        PlaceB(base, 1, 1);
        PlaceB(base, 1, 2);

        PlaceW(base, 0, 2);
        PlaceW(base, 0, 4);
        PlaceW(base, 0, 6);
        PlaceW(base, 1, 3);
        PlaceW(base, 1, 4);
        PlaceW(base, 1, 5);
        PlaceW(base, 1, 6);
        PlaceW(base, 2, 0);
        PlaceW(base, 2, 1);
        PlaceW(base, 2, 3);
        PlaceW(base, 2, 4);
        PlaceW(base, 2, 5);
        PlaceW(base, 3, 1);
        PlaceW(base, 3, 2);
        PlaceW(base, 3, 3);

        PlaceB(base, 0, 7);
        PlaceB(base, 1, 7);
        PlaceB(base, 2, 6);
        PlaceB(base, 3, 0);
        PlaceB(base, 3, 4);
        PlaceB(base, 3, 5);
        PlaceB(base, 3, 6);
        PlaceB(base, 4, 0);
        PlaceB(base, 4, 1);
        PlaceB(base, 4, 2);
        PlaceB(base, 4, 3);

        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        const std::vector<MoveOrPass> pv = {Mv(0, 3)};
        SekiCheckInput seki_in;
        seki_in.ctx = &(*ctx);
        seki_in.framed_pv = pv;
        seki_in.tier2_settled = true;
        seki_in.critical_replies_verified = true;
        const SekiCheckOutcome out = CheckSekiStructure(seki_in);
        EXPECT_EQ(out.result, SekiCheckResult::kIndeterminate);
        EXPECT_EQ(out.reason, "active_simple_ko_on_seki_boundary");
    }
}

TEST(SekiAndMatrixTest, StabilityThresholdAndDeepeningMatrix) {
    const TsumegoProblem problem = BuildSimpleCornerProblemForMatrixTests();
    const auto ctx = AnalyzeProblemF1(problem);
    ASSERT_TRUE(ctx.has_value());

    auto make_own = [&](float val) {
        auto own = MakeZeroOwnership();
        for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1)}) {
            own[MoveOrPass::from_coord(c).index] = val;
        }
        return own;
    };

    StatusClassificationInput base;
    base.tier2_settled = true;
    base.problem = &problem;
    base.ctx = &(*ctx);
    base.resolved_polarity = ctx->target.resolved_polarity;
    base.candidate_move = Mv(0, 0);

    // 1) diff = 0.09 (< 0.10) -> settles directly without deepening
    {
        auto in = base;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, make_own(0.84f));
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, make_own(0.75f));
        const auto res = ClassifyCandidateStatus(in);
        EXPECT_FALSE(res.stability_deepening_required);
        EXPECT_EQ(res.status, LifeStatus::kUnconditionalAlive);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kEngineEstimated);
    }

    {
        auto in = base;
        // An exit reason without a settled result cannot authenticate either ownership extreme.
        in.tier2_settled = false;
        for (auto reason : {Tier2BranchStopReason::kSettled, Tier2BranchStopReason::kRefuted,
                            Tier2BranchStopReason::kInsufficientEvidence}) {
            in.tier2_stop_reason = reason;
            for (float mean : {-0.70f, 0.70f}) {
                in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, make_own(mean));
                in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, make_own(mean));
                const auto pending = ClassifyCandidateStatus(in);
                EXPECT_EQ(pending.status, LifeStatus::kUnknown);
                EXPECT_EQ(pending.evidence_level, EvidenceLevel::kUnresolved);
            }
        }

    }

    // 2) diff == 0.10 (0.90 vs 0.80) -> MUST trigger deepening; unattempted remains kUnknown
    {
        auto in = base;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, make_own(0.90f));
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, make_own(0.80f));
        const auto res = ClassifyCandidateStatus(in);
        EXPECT_TRUE(res.stability_deepening_required);
        EXPECT_FALSE(res.stability_deepening_resolved);
        EXPECT_EQ(res.status, LifeStatus::kUnknown);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kUnresolved);
    }

    // 3) diff > 0.10 -> resolved after deepening converges (< 0.10)
    {
        auto in = base;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, make_own(0.92f));
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, make_own(0.74f));
        in.stability_deepening_attempted = true;
        in.deepened_strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 128U, make_own(0.85f));
        in.deepened_lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 128U, make_own(0.81f));
        const auto res = ClassifyCandidateStatus(in);
        EXPECT_TRUE(res.stability_deepening_required);
        EXPECT_TRUE(res.stability_deepening_resolved);
        EXPECT_EQ(res.status, LifeStatus::kUnconditionalAlive);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kEngineEstimated);
    }

    // 4) diff > 0.10 and deepened probes still diverge (>= 0.10) -> kUnknown / kUnresolved
    {
        auto in = base;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, make_own(0.92f));
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, make_own(0.74f));
        in.stability_deepening_attempted = true;
        in.deepened_strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 128U, make_own(0.86f));
        in.deepened_lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 128U, make_own(0.75f));
        const auto res = ClassifyCandidateStatus(in);
        EXPECT_TRUE(res.stability_deepening_required);
        EXPECT_FALSE(res.stability_deepening_resolved);
        EXPECT_EQ(res.status, LifeStatus::kUnknown);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kUnresolved);
    }
}

TEST(SekiAndMatrixTest, GrayZoneAndFixedWitnessUnionSensitivity) {
    // 1) Gray zone [0.60, 0.65) even when stable -> kUnknown / kUnresolved
    {
        const TsumegoProblem problem = BuildSimpleCornerProblemForMatrixTests();
        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        auto own_s = MakeZeroOwnership();
        auto own_l = MakeZeroOwnership();
        for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1)}) {
            own_s[MoveOrPass::from_coord(c).index] = 0.62f;
            own_l[MoveOrPass::from_coord(c).index] = 0.63f;
        }
        StatusClassificationInput in;
        in.problem = &problem;
        in.ctx = &(*ctx);
        in.resolved_polarity = ctx->target.resolved_polarity;
        in.candidate_move = Mv(0, 0);
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own_s);
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own_l);

        const auto res = ClassifyCandidateStatus(in);
        EXPECT_EQ(res.status, LifeStatus::kUnknown);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kUnresolved);
    }

    // 2) kLiveInZone: real unframed PV witness attribution + fixed witness union sensitivity + rejection of fake/empty witness
    {
        TsumegoProblem problem;
        problem.to_play = Color::kBlack;
        problem.polarity = ProblemPolarity::kLive;
        problem.survival_semantics = SurvivalSemantics::kLiveInZone;

        BitMask361 zone;
        zone.set(Pt(0, 0));
        zone.set(Pt(0, 1));
        zone.set(Pt(1, 0));
        zone.set(Pt(1, 1));
        problem.target_zone = zone;

        // Dead original stone at (0,1), open liberty at (0,2) so {(0,0),(0,1),(1,0),(1,1)} can legally live in zone.
        PlaceB(problem.initial_board, 0, 1);
        PlaceW(problem.initial_board, 0, 3);
        PlaceW(problem.initial_board, 1, 3);
        PlaceW(problem.initial_board, 2, 0);
        PlaceW(problem.initial_board, 2, 1);
        PlaceW(problem.initial_board, 2, 2);
        PlaceW(problem.initial_board, 2, 3);

        // Pre-existing unrelated alive corner at bottom-right (must never be attributed).
        PlaceB(problem.initial_board, 17, 17);
        PlaceB(problem.initial_board, 17, 18);
        PlaceB(problem.initial_board, 18, 17);

        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        BitMask361 expected_union;
        expected_union.set(Pt(0, 0));
        expected_union.set(Pt(0, 1));
        expected_union.set(Pt(1, 0));
        expected_union.set(Pt(1, 1));

        auto own_s = MakeZeroOwnership();
        own_s[Mv(0, 0).index] = 0.30f;
        own_s[Mv(0, 1).index] = 0.90f;
        own_s[Mv(1, 0).index] = 0.90f;
        own_s[Mv(1, 1).index] = 0.30f;
        own_s[Mv(17, 17).index] = -0.95f;

        auto own_l = MakeZeroOwnership();
        for (const Coord c : {Pt(0, 0), Pt(0, 1), Pt(1, 0), Pt(1, 1)}) {
            own_l[MoveOrPass::from_coord(c).index] = 0.90f;
        }
        own_l[Mv(17, 17).index] = -0.95f;

        // Positive control: strict PV reaches {(0,1),(1,0)}, lenient PV legally adds (0,0) and (1,1).
        // Fixed union W = strict_w | lenient_w (4 points): strict = 0.60, lenient = 0.90, diff = 0.30 -> deepening.
        StatusClassificationInput in;
        in.problem = &problem;
        in.ctx = &(*ctx);
        in.resolved_polarity = ctx->target.resolved_polarity;
        in.candidate_move = Mv(1, 0);
        in.strict_evidence = MakeProbeEvidence(
            ProbeVariant::kStrict, 64U, own_s, {Mv(1, 0)});
        in.lenient_evidence = MakeProbeEvidence(
            ProbeVariant::kLenient, 64U, own_l, {Mv(1, 0), Mv(5, 5), Mv(0, 0), Mv(5, 6), Mv(1, 1)});

        const auto res = ClassifyCandidateStatus(in);
        EXPECT_NEAR(res.strict_target_ownership_mean, 0.60, 1e-6);
        EXPECT_NEAR(res.lenient_target_ownership_mean, 0.90, 1e-6);
        EXPECT_EQ(res.witness_union_mask, expected_union);
        EXPECT_FALSE(res.witness_union_mask.test(Pt(17, 17)));
        EXPECT_TRUE(res.stability_deepening_required);
        EXPECT_EQ(res.status, LifeStatus::kUnknown);

        // Negative control (P1): Spoofed mask including unrelated (17, 17) must be rejected cleanly.
        StatusClassificationInput spoofed = in;
        BitMask361 spoofed_mask;
        spoofed_mask.set(Pt(0, 1));
        spoofed_mask.set(Pt(1, 0));
        spoofed_mask.set(Pt(17, 17));
        spoofed.strict_witness_stones = spoofed_mask;
        const auto spoofed_res = ClassifyCandidateStatus(spoofed);
        EXPECT_EQ(spoofed_res.status, LifeStatus::kUnknown);
        EXPECT_EQ(spoofed_res.evidence_level, EvidenceLevel::kUnresolved);
    }

    // 2b) Deepening re-authenticates zone witness from deepened samples (Round-2 Review P1 #3).
    {
        TsumegoProblem deep_zone;
        deep_zone.to_play = Color::kBlack;
        deep_zone.polarity = ProblemPolarity::kLive;
        deep_zone.survival_semantics = SurvivalSemantics::kLiveInZone;

        BitMask361 zone;
        zone.set(Pt(0, 0));
        zone.set(Pt(0, 1));
        zone.set(Pt(0, 2));
        deep_zone.target_zone = zone;

        // B(0,1) has 2 liberties (0,0) and (0,2); W surrounds (0,3),(1,0),(1,1),(1,2).
        PlaceB(deep_zone.initial_board, 0, 1);
        PlaceW(deep_zone.initial_board, 0, 3);
        PlaceW(deep_zone.initial_board, 1, 0);
        PlaceW(deep_zone.initial_board, 1, 1);
        PlaceW(deep_zone.initial_board, 1, 2);

        const auto ctx = AnalyzeProblemF1(deep_zone);
        ASSERT_TRUE(ctx.has_value());

        auto own_base_s = MakeZeroOwnership();
        auto own_base_l = MakeZeroOwnership();
        own_base_s[Mv(0, 1).index] = 0.65f;
        own_base_l[Mv(0, 1).index] = 0.85f; // diff = 0.20 >= 0.10 -> triggers deepening

        auto own_deep_alive = MakeZeroOwnership();
        own_deep_alive[Mv(0, 0).index] = 0.85f;
        own_deep_alive[Mv(0, 1).index] = 0.85f;
        own_deep_alive[Mv(0, 2).index] = 0.85f;

        auto own_deep_dead = MakeZeroOwnership();
        own_deep_dead[Mv(0, 0).index] = -0.85f;
        own_deep_dead[Mv(0, 1).index] = -0.85f;
        own_deep_dead[Mv(0, 2).index] = -0.85f;

        // Deepened PV captures B(0,1): B(5,5) -> W(0,2) -> B(6,6) -> W(0,0) => surviving witness = empty!
        const std::vector<MoveOrPass> capture_pv = {Mv(5, 5), Mv(0, 2), Mv(6, 6), Mv(0, 0)};

        StatusClassificationInput in;
        in.tier2_settled = true;
        in.problem = &deep_zone;
        in.ctx = &(*ctx);
        in.resolved_polarity = ctx->target.resolved_polarity;
        in.candidate_move = Mv(5, 5);
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own_base_s, {Mv(5, 5)});
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own_base_l, {Mv(5, 5)});
        in.stability_deepening_attempted = true;
        in.deepened_strict_evidence =
            MakeProbeEvidence(ProbeVariant::kStrict, 128U, own_deep_alive, capture_pv);
        in.deepened_lenient_evidence =
            MakeProbeEvidence(ProbeVariant::kLenient, 128U, own_deep_alive, capture_pv);

        // Negative control: vanished witness after deepening must NOT reuse stale {(0,1)} to classify alive!
        const auto vanished_res = ClassifyCandidateStatus(in);
        EXPECT_TRUE(vanished_res.witness_union_mask.empty());
        EXPECT_EQ(vanished_res.status, LifeStatus::kUnknown);
        EXPECT_EQ(vanished_res.evidence_level, EvidenceLevel::kUnresolved);

        // Death fallback: empty deepened witness with <= -0.65 over target_zone confirms kDead.
        in.deepened_strict_evidence =
            MakeProbeEvidence(ProbeVariant::kStrict, 128U, own_deep_dead, capture_pv);
        in.deepened_lenient_evidence =
            MakeProbeEvidence(ProbeVariant::kLenient, 128U, own_deep_dead, capture_pv);
        const auto dead_res = ClassifyCandidateStatus(in);
        EXPECT_EQ(dead_res.status, LifeStatus::kDead);
        EXPECT_EQ(dead_res.evidence_level, EvidenceLevel::kEngineEstimated);

        // Positive control: deepened samples with surviving witness converging (< 0.10) classify alive.
        auto own_deep_l2 = own_deep_alive;
        own_deep_l2[Mv(0, 1).index] = 0.81f;
        in.deepened_strict_evidence =
            MakeProbeEvidence(ProbeVariant::kStrict, 128U, own_deep_alive, {Mv(5, 5)});
        in.deepened_lenient_evidence =
            MakeProbeEvidence(ProbeVariant::kLenient, 128U, own_deep_l2, {Mv(5, 5)});
        const auto alive_res = ClassifyCandidateStatus(in);
        EXPECT_TRUE(alive_res.stability_deepening_resolved);
        EXPECT_EQ(alive_res.status, LifeStatus::kUnconditionalAlive);
        EXPECT_EQ(alive_res.evidence_level, EvidenceLevel::kEngineEstimated);
    }

    // 3) All-empty target_zone (P1): fabricated target_zone witness with +0.90/+0.90 must be rejected;
    // empty surviving witness only falls back to target_zone for death confirmation (<= -0.65).
    {
        TsumegoProblem problem;
        problem.to_play = Color::kBlack;
        problem.polarity = ProblemPolarity::kLive;
        problem.survival_semantics = SurvivalSemantics::kLiveInZone;

        BitMask361 zone;
        zone.set(Pt(0, 0));
        zone.set(Pt(0, 1));
        problem.target_zone = zone;
        PlaceW(problem.initial_board, 0, 2);
        PlaceW(problem.initial_board, 1, 0);
        PlaceW(problem.initial_board, 1, 1);

        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        auto own_pos = MakeZeroOwnership();
        own_pos[Mv(0, 0).index] = 0.90f;
        own_pos[Mv(0, 1).index] = 0.90f;

        StatusClassificationInput fake_zone_witness;
        fake_zone_witness.tier2_settled = true;
        fake_zone_witness.problem = &problem;
        fake_zone_witness.ctx = &(*ctx);
        fake_zone_witness.resolved_polarity = ctx->target.resolved_polarity;
        fake_zone_witness.candidate_move = Mv(5, 5);
        fake_zone_witness.strict_witness_stones = zone;
        fake_zone_witness.lenient_witness_stones = zone;
        fake_zone_witness.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own_pos);
        fake_zone_witness.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own_pos);
        const auto rejected_fake = ClassifyCandidateStatus(fake_zone_witness);
        EXPECT_EQ(rejected_fake.status, LifeStatus::kUnknown);
        EXPECT_EQ(rejected_fake.evidence_level, EvidenceLevel::kUnresolved);

        // With empty witness (honest) + positive ownership over empty zone -> must stay kUnknown.
        fake_zone_witness.strict_witness_stones = BitMask361{};
        fake_zone_witness.lenient_witness_stones = BitMask361{};
        const auto rejected_alive = ClassifyCandidateStatus(fake_zone_witness);
        EXPECT_EQ(rejected_alive.status, LifeStatus::kUnknown);
        EXPECT_EQ(rejected_alive.evidence_level, EvidenceLevel::kUnresolved);

        // With empty witness + <= -0.65 ownership -> confirmed kDead in zone.
        auto own_dead = MakeZeroOwnership();
        own_dead[Mv(0, 0).index] = -0.85f;
        own_dead[Mv(0, 1).index] = -0.85f;
        fake_zone_witness.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own_dead);
        fake_zone_witness.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own_dead);
        const auto dead_res = ClassifyCandidateStatus(fake_zone_witness);
        EXPECT_EQ(dead_res.status, LifeStatus::kDead);
        EXPECT_EQ(dead_res.evidence_level, EvidenceLevel::kEngineEstimated);
    }
}

TEST(SekiAndMatrixTest, SingleKoWitnessValidationAndFavorableUnfavorableKo) {
    const TsumegoProblem problem = BuildGenuineSingleKoProblem();
    const auto ctx = AnalyzeProblemF1(problem);
    ASSERT_TRUE(ctx.has_value());

    auto make_own = [&](float val) {
        auto own = MakeZeroOwnership();
        for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1), Pt(1, 2), Pt(0, 3)}) {
            own[MoveOrPass::from_coord(c).index] = val;
        }
        return own;
    };

    KoExchangeWitnessInput valid_witness;
    valid_witness.has_single_ko_witness = true;
    valid_witness.distinct_ko_count = 1U;
    valid_witness.eternal_life_or_cycle_detected = false;
    valid_witness.first_capture_side = Color::kWhite;
    valid_witness.first_threat_side = Color::kBlack;
    valid_witness.approach_extra_plies = 0;
    valid_witness.exchange_delta_solver = 1.5;
    valid_witness.answered_branch = {
        true,
        false,
        {Mv(10, 10), Mv(10, 11), Mv(0, 3)},
        "B plays threat -> W answers -> B recaptures ko at (0,3)"};
    valid_witness.ignored_branch = {
        true,
        false,
        {Mv(10, 10), Mv(0, 3)},
        "B plays threat -> W connects/resolves ko at (0,3)"};
    valid_witness.unframed_ko_replay_valid = true;
    valid_witness.ko_replay_moves = {Mv(0, 2)};

    StatusClassificationInput base;
    base.tier2_settled = true;
    base.problem = &problem;
    base.ctx = &(*ctx);
    base.resolved_polarity = ProblemPolarity::kKill;
    base.candidate_move = Mv(0, 2);
    base.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, make_own(-0.85f));
    base.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, make_own(+0.85f));
    base.ko_witness = valid_witness;

    // 1) Equal probe <= -0.60 with real replayed single-ko witness -> kDefenderUnfavorableKo (Kill: "攻方有利劫")
    {
        auto in = base;
        in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(-0.78f));
        const auto res = ClassifyCandidateStatus(in);
        EXPECT_EQ(res.status, LifeStatus::kDefenderUnfavorableKo);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kEngineEstimated);
        EXPECT_EQ(res.solver_facing_label, "攻方有利劫");
        EXPECT_TRUE(res.ko_diagnostic.involved);
        EXPECT_TRUE(res.ko_diagnostic.first_capture_side.has_value());
        EXPECT_TRUE(res.ko_diagnostic.exchange_delta_solver.has_value());
        EXPECT_EQ(res.ko_diagnostic.approach_extra_plies, std::optional<int32_t>{0});
    }

    // 1b) K10: approach_extra_plies supports nullopt (unmeasured), 0, and >0; rejects negative.
    {
        auto in = base;
        in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(-0.78f));

        in.ko_witness = valid_witness;
        in.ko_witness->approach_extra_plies = std::nullopt;
        const auto res_null = ClassifyCandidateStatus(in);
        EXPECT_EQ(res_null.status, LifeStatus::kDefenderUnfavorableKo);
        EXPECT_FALSE(res_null.ko_diagnostic.approach_extra_plies.has_value());

        in.ko_witness->approach_extra_plies = 2;
        const auto res_pos = ClassifyCandidateStatus(in);
        EXPECT_EQ(res_pos.status, LifeStatus::kDefenderUnfavorableKo);
        EXPECT_EQ(res_pos.ko_diagnostic.approach_extra_plies, std::optional<int32_t>{2});

        in.ko_witness->approach_extra_plies = -1;
        const auto res_neg = ClassifyCandidateStatus(in);
        EXPECT_EQ(res_neg.status, LifeStatus::kUnknown);
        EXPECT_EQ(res_neg.ko_diagnostic_reason, "ko_exchange_witness_incomplete_or_invalid");
    }

    // 2) Equal probe >= +0.60 with coherent favorable-to-defender witness & minimax deltas -> kDefenderFavorableKo
    {
        auto in = base;
        KoExchangeWitnessInput fav_witness = valid_witness;
        fav_witness.exchange_delta_solver = -1.5;
        fav_witness.answered_branch = {
            true,
            true,
            {Mv(10, 10), Mv(10, 11), Mv(0, 3)},
            "B plays threat -> W answers -> B recaptures and lives",
            -2.0};
        fav_witness.ignored_branch = {
            true,
            true,
            {Mv(10, 10), Mv(0, 3)},
            "W ignores threat -> W wins corner ko but B profits larger elsewhere",
            -1.5};
        in.ko_witness = fav_witness;
        in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(+0.75f));
        const auto res = ClassifyCandidateStatus(in);
        EXPECT_EQ(res.status, LifeStatus::kDefenderFavorableKo);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kEngineEstimated);
    }

    // 2b) Negative (Round-2 Review P1 #4): Mismatched branch threat move, contradictory delta, and ROI escape.
    {
        auto in = base;
        in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(-0.78f));

        // Different initiating threat moves between answered and ignored branches -> kUnknown.
        in.ko_witness = valid_witness;
        in.ko_witness->ignored_branch.replay_moves[0] = Mv(11, 11);
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kUnknown);

        // Exchange delta sign contradicts equal probe / branch favorability -> kUnknown.
        in.ko_witness = valid_witness;
        in.ko_witness->exchange_delta_solver = -2.0;
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kUnknown);

        // Per-branch deltas inconsistent with minimax exchange_delta_solver -> kUnknown.
        in.ko_witness = valid_witness;
        in.ko_witness->answered_branch.exchange_delta_solver = 1.0;
        in.ko_witness->ignored_branch.exchange_delta_solver = 3.0;
        in.ko_witness->exchange_delta_solver = 1.5; // W is chooser & solver: minimax max(1.0, 3.0) = 3.0 != 1.5
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kUnknown);
        in.ko_witness->exchange_delta_solver = 3.0; // Exact minimax delta passes
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kDefenderUnfavorableKo);

        // Framed single-ko ROI enforcement: in-ROI threat move passes; out-of-ROI move rejected.
        TsumegoProblem framed_problem;
        framed_problem.to_play = Color::kWhite;
        framed_problem.polarity = ProblemPolarity::kKill;
        framed_problem.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        framed_problem.target_coord = Pt(0, 1);

        BoardState& fb = framed_problem.initial_board;
        PlaceB(fb, 0, 1);
        PlaceB(fb, 1, 0);
        PlaceB(fb, 1, 1);
        PlaceB(fb, 1, 2);
        PlaceB(fb, 0, 3); // Single ko stone in atari at (0,2)
        // Compact connected White enclosing wall around the corner
        PlaceW(fb, 0, 4);
        PlaceW(fb, 1, 3);
        PlaceW(fb, 1, 4);
        PlaceW(fb, 2, 0);
        PlaceW(fb, 2, 1);
        PlaceW(fb, 2, 2);
        PlaceW(fb, 2, 3);

        const auto framed_ctx = AnalyzeProblemF1(framed_problem);
        ASSERT_TRUE(framed_ctx.has_value()) << framed_ctx.error().detail.reason;

        const FramingConfig framing_cfg = MakeFramingConfig(SolverConfig{});
        const auto framed = FrameTsumegoProblem(framed_problem, *framed_ctx, framing_cfg);
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;
        const BitMask361 art = ExtractArtificialProbeMoves(*framed);
        const BitMask361& roi = framed->roi.roi_mask;

        std::optional<MoveOrPass> in_roi_a;
        std::optional<MoveOrPass> in_roi_b;
        std::optional<MoveOrPass> out_roi_move;
        std::vector<MoveOrPass> legal_roi_moves;
        SurvivalTracker check_t = framed_ctx->survival_tracker;
        ASSERT_TRUE(check_t.play(Mv(0, 2)).has_value());
        const BitMask361 occ =
            check_t.board().black_stones | check_t.board().white_stones | art;
        for (uint16_t idx = 0; idx < kBoardIntersections; ++idx) {
            const MoveOrPass cand{idx};
            if (occ.test(idx)) {
                continue;
            }
            const Coord c = cand.to_coord();
            if (c.row < 3U && c.col < 5U) {
                continue;
            }
            if (roi.test(idx) && check_t.is_legal(cand)) {
                legal_roi_moves.push_back(cand);
            } else if (!roi.test(idx) && !out_roi_move.has_value() && check_t.is_legal(cand)) {
                out_roi_move = cand;
            }
        }
        for (std::size_t ai = 0; ai < legal_roi_moves.size() && !in_roi_b.has_value(); ++ai) {
            const Coord ca = legal_roi_moves[ai].to_coord();
            SurvivalTracker after_a = check_t;
            if (!after_a.play(legal_roi_moves[ai]).has_value()) {
                continue;
            }
            for (std::size_t bi = 0; bi < legal_roi_moves.size(); ++bi) {
                if (bi == ai) {
                    continue;
                }
                const Coord cb = legal_roi_moves[bi].to_coord();
                const int dr = std::abs(static_cast<int>(ca.row) - static_cast<int>(cb.row));
                const int dc = std::abs(static_cast<int>(ca.col) - static_cast<int>(cb.col));
                if (std::max(dr, dc) <= 2 && after_a.is_legal(legal_roi_moves[bi])) {
                    in_roi_a = legal_roi_moves[ai];
                    in_roi_b = legal_roi_moves[bi];
                    break;
                }
            }
        }
        if (in_roi_a.has_value() && in_roi_b.has_value() && out_roi_move.has_value()) {
            StatusClassificationInput framed_in;
            framed_in.tier2_settled = true;
            framed_in.problem = &framed_problem;
            framed_in.ctx = &(*framed_ctx);
            framed_in.framed = &(*framed);
            framed_in.resolved_polarity = ProblemPolarity::kKill;
            framed_in.candidate_move = Mv(0, 2);
            framed_in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, make_own(-0.85f));
            framed_in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, make_own(+0.85f));
            framed_in.equal_evidence =
                MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(-0.78f));
            framed_in.ko_witness = valid_witness;
            framed_in.ko_witness->answered_branch.replay_moves = {*in_roi_a, *in_roi_b, Mv(0, 3)};
            framed_in.ko_witness->ignored_branch.replay_moves = {*in_roi_a, Mv(0, 3)};
            EXPECT_EQ(ClassifyCandidateStatus(framed_in).status, LifeStatus::kDefenderUnfavorableKo);

            framed_in.ko_witness->answered_branch.replay_moves = {*out_roi_move, *in_roi_b, Mv(0, 3)};
            framed_in.ko_witness->ignored_branch.replay_moves = {*out_roi_move, Mv(0, 3)};
            const auto out_roi_res = ClassifyCandidateStatus(framed_in);
            EXPECT_EQ(out_roi_res.status, LifeStatus::kUnknown);
            EXPECT_EQ(out_roi_res.evidence_level, EvidenceLevel::kUnresolved);
        } else {
            ADD_FAILURE() << "Could not find in-ROI and out-of-ROI moves on framed single-ko test.";
        }
    }

    // 3) Negative (P1): Inverted flip (strict +0.85, lenient -0.85) MUST be rejected -> kUnknown / kUnresolved.
    {
        auto in = base;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, make_own(+0.85f));
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, make_own(-0.85f));
        in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(-0.78f));
        const auto res = ClassifyCandidateStatus(in);
        EXPECT_EQ(res.status, LifeStatus::kUnknown);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_FALSE(res.ko_diagnostic.involved);
    }

    // 4) Negative (P1): Empty ko_replay_moves or replay without capture/ko point -> kUnknown / kUnresolved.
    {
        auto in = base;
        in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(-0.78f));
        in.ko_witness->ko_replay_moves.clear();
        const auto empty_replay = ClassifyCandidateStatus(in);
        EXPECT_EQ(empty_replay.status, LifeStatus::kUnknown);
        EXPECT_EQ(empty_replay.evidence_level, EvidenceLevel::kUnresolved);

        // Legal candidate Mv(12, 12) makes no capture and sets no ko point
        in.candidate_move = Mv(12, 12);
        in.ko_witness = valid_witness;
        in.ko_witness->ko_replay_moves = {Mv(12, 12)};
        const auto non_ko_replay = ClassifyCandidateStatus(in);
        EXPECT_EQ(non_ko_replay.status, LifeStatus::kUnknown);
        EXPECT_EQ(non_ko_replay.evidence_level, EvidenceLevel::kUnresolved);
    }

    // 5) Negative (P1): Invalid answered_branch / ignored_branch replay or wrong first_capture_side -> kUnknown
    {
        auto in = base;
        in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(-0.78f));

        in.ko_witness = valid_witness;
        in.ko_witness->answered_branch.replay_moves = {Mv(10, 10), Mv(10, 11), Mv(10, 12)}; // No recapture at (0,3)
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kUnknown);

        in.ko_witness = valid_witness;
        in.ko_witness->ignored_branch.replay_moves = {Mv(10, 10), Mv(10, 11)}; // Did not resolve ko
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kUnknown);

        in.ko_witness = valid_witness;
        in.ko_witness->first_capture_side = Color::kBlack; // Contradicts W capture
        in.ko_witness->first_threat_side = Color::kWhite;
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kUnknown);
    }

    // 6) Ambiguous equal probe / multi-ko / cycle / missing witness -> kUnknown
    {
        auto in = base;
        in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(-0.10f));
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kUnknown);

        in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(-0.78f));
        in.ko_witness->distinct_ko_count = 2U;
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kUnknown);

        in.ko_witness = valid_witness;
        in.ko_witness->eternal_life_or_cycle_detected = true;
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kUnknown);

        in.ko_witness = std::nullopt;
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kUnknown);
    }

    // 7) kKoOnlyWithoutHistory / kIncompleteKoOnly strictly forbids classification
    {
        TsumegoProblem ko_only_problem = problem;
        ko_only_problem.history_origin = HistoryOrigin::kKoOnlyWithoutHistory;
        ko_only_problem.initial_ko_point = Pt(4, 4);

        ResolvedProblemContext stale_or_ko_ctx = *ctx;
        stale_or_ko_ctx.history.history_assumption = HistoryAssumption::kIncompleteKoOnly;

        auto in = base;
        in.problem = &ko_only_problem;
        in.ctx = &stale_or_ko_ctx;
        in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(-0.80f));
        const auto res = ClassifyCandidateStatus(in);
        EXPECT_EQ(res.status, LifeStatus::kUnknown);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kUnresolved);
    }
}

TEST(SekiAndMatrixTest, OneVisitRuleProvenExemptAndBaselineClampedDisabled) {
    // 1) 1-ply unframed capture proves kDead with only 1 probe visit (exempt from min_candidate_visits = 30)
    {
        TsumegoProblem problem;
        problem.to_play = Color::kWhite;
        problem.polarity = ProblemPolarity::kKill;
        problem.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        problem.target_coord = Pt(0, 0);

        PlaceB(problem.initial_board, 0, 0);
        PlaceW(problem.initial_board, 0, 1);

        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        const auto own = MakeZeroOwnership();
        StatusClassificationInput in;
        in.problem = &problem;
        in.ctx = &(*ctx);
        in.resolved_polarity = ProblemPolarity::kKill;
        in.candidate_move = Mv(1, 0);
        in.budget_config.min_candidate_visits = 30U;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 1U, own);
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 1U, own);

        const auto res = ClassifyCandidateStatus(in);
        EXPECT_EQ(res.status, LifeStatus::kDead);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kRuleProven);
        EXPECT_TRUE(res.satisfies_target);
        EXPECT_FALSE(res.seki_check_result.has_value());
        EXPECT_FALSE(res.seki_check_reason.empty());
    }

    // 2) Forged original_rule_proof on a non-rule-proven candidate is rejected -> kUnknown
    {
        const TsumegoProblem problem = BuildSimpleCornerProblemForMatrixTests();
        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        OriginalBoardProof forged;
        forged.proven = true;
        forged.status = LifeStatus::kUnconditionalAlive;
        forged.evidence_level = EvidenceLevel::kRuleProven;

        auto own = MakeZeroOwnership();
        for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1)}) {
            own[MoveOrPass::from_coord(c).index] = 0.90f;
        }
        StatusClassificationInput in;
        in.problem = &problem;
        in.ctx = &(*ctx);
        in.resolved_polarity = ctx->target.resolved_polarity;
        in.candidate_move = Mv(0, 0);
        in.original_rule_proof = forged;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own);
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own);

        const auto res = ClassifyCandidateStatus(in);
        EXPECT_EQ(res.status, LifeStatus::kUnknown);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kUnresolved);
    }

    // 3) Baseline shift / clamped komi disables engine qualitative classification -> kUnknown / kUnresolved
    {
        const TsumegoProblem problem = BuildSimpleCornerProblemForMatrixTests();
        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        auto own = MakeZeroOwnership();
        for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1)}) {
            own[MoveOrPass::from_coord(c).index] = 0.90f;
        }
        StatusClassificationInput in;
        in.problem = &problem;
        in.ctx = &(*ctx);
        in.resolved_polarity = ctx->target.resolved_polarity;
        in.candidate_move = Mv(0, 0);
        in.framing_qualitative_disabled = true;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own);
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own);

        const auto res = ClassifyCandidateStatus(in);
        EXPECT_EQ(res.status, LifeStatus::kUnknown);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_FALSE(res.seki_check_reason.empty());
    }

    // 4) PV root-move mismatch, probe variant mismatch, and kKeepOriginalChain probe PV identity check (P1 #5).
    {
        const TsumegoProblem problem = BuildSimpleCornerProblemForMatrixTests();
        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        auto own = MakeZeroOwnership();
        for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1)}) {
            own[MoveOrPass::from_coord(c).index] = 0.90f;
        }
        StatusClassificationInput in;
        in.problem = &problem;
        in.ctx = &(*ctx);
        in.resolved_polarity = ctx->target.resolved_polarity;
        in.candidate_move = Mv(0, 0);
        in.pv = {Mv(0, 2)};
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own);
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own);

        const auto pv_mismatch = ClassifyCandidateStatus(in);
        ASSERT_TRUE(pv_mismatch.seki_check_result.has_value());
        EXPECT_EQ(*pv_mismatch.seki_check_result, SekiCheckResult::kIndeterminate);
        EXPECT_EQ(pv_mismatch.status, LifeStatus::kUnknown);
        EXPECT_EQ(pv_mismatch.evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(pv_mismatch.seki_check_reason, "pv_root_move_mismatch");

        in.pv = {Mv(0, 0)};
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own);
        const auto probe_mismatch = ClassifyCandidateStatus(in);
        EXPECT_EQ(probe_mismatch.status, LifeStatus::kUnknown);
        EXPECT_EQ(probe_mismatch.evidence_level, EvidenceLevel::kUnresolved);

        // kKeepOriginalChain: non-empty strict_evidence.pv[0] != candidate_move MUST be rejected (P1 #5).
        StatusClassificationInput sample_pv_mismatch;
        sample_pv_mismatch.tier2_settled = true;
        sample_pv_mismatch.problem = &problem;
        sample_pv_mismatch.ctx = &(*ctx);
        sample_pv_mismatch.resolved_polarity = ctx->target.resolved_polarity;
        sample_pv_mismatch.candidate_move = Mv(0, 0);
        sample_pv_mismatch.strict_evidence =
            MakeProbeEvidence(ProbeVariant::kStrict, 64U, own, {Mv(2, 0)});
        sample_pv_mismatch.lenient_evidence =
            MakeProbeEvidence(ProbeVariant::kLenient, 64U, own, {Mv(0, 0)});
        const auto bad_sample_pv = ClassifyCandidateStatus(sample_pv_mismatch);
        EXPECT_EQ(bad_sample_pv.status, LifeStatus::kUnknown);
        EXPECT_EQ(bad_sample_pv.evidence_level, EvidenceLevel::kUnresolved);

        // Empty sample.pv (T4.2 single-step refill) and matching sample.pv[0] both pass cleanly.
        sample_pv_mismatch.strict_evidence =
            MakeProbeEvidence(ProbeVariant::kStrict, 64U, own, {});
        const auto empty_refill_pv = ClassifyCandidateStatus(sample_pv_mismatch);
        EXPECT_EQ(empty_refill_pv.status, LifeStatus::kUnconditionalAlive);
        EXPECT_EQ(empty_refill_pv.evidence_level, EvidenceLevel::kEngineEstimated);
    }
}

TEST(SekiAndMatrixTest, ReviewRegressions_ContextBindingGateAndTier2RefutedConsistency) {
    // Regression 1 (Review P1 #1): Stale ctx from another problem must NEVER grant Rule 0 proof.
    {
        TsumegoProblem problem_old;
        problem_old.to_play = Color::kWhite;
        problem_old.polarity = ProblemPolarity::kKill;
        problem_old.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        problem_old.target_coord = Pt(0, 0);
        PlaceB(problem_old.initial_board, 0, 0);
        PlaceW(problem_old.initial_board, 0, 1);

        const auto old_ctx = AnalyzeProblemF1(problem_old);
        ASSERT_TRUE(old_ctx.has_value());

        // New problem has extra liberty for B(0,0) -> Mv(1,0) does NOT capture!
        TsumegoProblem problem_new = problem_old;
        PlaceB(problem_new.initial_board, 0, 0);
        PlaceB(problem_new.initial_board, 0, 1);
        problem_new.initial_board.white_stones.reset(Pt(0, 1));
        PlaceW(problem_new.initial_board, 0, 2);

        const auto own = MakeZeroOwnership();
        StatusClassificationInput in;
        in.problem = &problem_new;
        in.ctx = &(*old_ctx);
        in.resolved_polarity = ProblemPolarity::kKill;
        in.candidate_move = Mv(1, 0);
        in.budget_config.min_candidate_visits = 30U;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 1U, own);
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 1U, own);

        const auto mismatched = ClassifyCandidateStatus(in);
        EXPECT_EQ(mismatched.status, LifeStatus::kUnknown);
        EXPECT_EQ(mismatched.evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_FALSE(mismatched.satisfies_target);

        // Positive control: matching problem & ctx still grants kRuleProven(kDead) at 1 visit.
        in.problem = &problem_old;
        const auto matched = ClassifyCandidateStatus(in);
        EXPECT_EQ(matched.status, LifeStatus::kDead);
        EXPECT_EQ(matched.evidence_level, EvidenceLevel::kRuleProven);
        EXPECT_TRUE(matched.satisfies_target);

        // Round-2 Review P2 #6: explicit original_rule_proof rejects empty proof_source or witness_stones.
        const auto real_proof = EvaluateCandidateMoveProof(old_ctx->survival_tracker, Mv(1, 0));
        ASSERT_TRUE(real_proof.has_value());
        ASSERT_TRUE(real_proof->proven);

        {
            StatusClassificationInput strict_check = in;
            OriginalBoardProof stripped_source = *real_proof;
            stripped_source.proof_source.clear();
            strict_check.original_rule_proof = stripped_source;
            const auto res = ClassifyCandidateStatus(strict_check);
            EXPECT_EQ(res.status, LifeStatus::kUnknown);
            EXPECT_EQ(res.evidence_level, EvidenceLevel::kUnresolved);
        }
        {
            StatusClassificationInput strict_check = in;
            OriginalBoardProof intact = *real_proof;
            strict_check.original_rule_proof = intact;
            const auto res = ClassifyCandidateStatus(strict_check);
            EXPECT_EQ(res.status, LifeStatus::kDead);
            EXPECT_EQ(res.evidence_level, EvidenceLevel::kRuleProven);
        }
    }

    // Regression 2 (Review P1 #2) & Regression 3 (Review P2 #7):
    // Tier-2 refutation cannot bypass min_candidate_visits, and settled kRefuted re-enters F5 cleanly.
    {
        const TsumegoProblem problem = BuildSimpleCornerProblemForMatrixTests();
        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        auto make_own = [&](float val) {
            auto own = MakeZeroOwnership();
            for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1)}) {
                own[MoveOrPass::from_coord(c).index] = val;
            }
            return own;
        };

        // P1 #2: Missing / 0-visit probes with has_tier2_override=true & tier2_status=kDead -> MUST be kUnknown.
        {
            StatusClassificationInput in;
            in.problem = &problem;
            in.ctx = &(*ctx);
            in.resolved_polarity = ProblemPolarity::kLive;
            in.candidate_move = Mv(0, 0);
            in.budget_config.min_candidate_visits = 30U;
            in.has_tier2_override = true;
            in.tier2_status = LifeStatus::kDead;
            in.tier2_evidence_level = EvidenceLevel::kEngineEstimated;
            in.tier2_settled = true;
            in.critical_replies_verified = true;
            in.tier2_stop_reason = Tier2BranchStopReason::kRefuted;
            in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 0U, make_own(-0.85f));
            in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 0U, make_own(-0.85f));

            const auto gated = ClassifyCandidateStatus(in);
            EXPECT_EQ(gated.status, LifeStatus::kUnknown);
            EXPECT_EQ(gated.evidence_level, EvidenceLevel::kUnresolved);
        }

        // P2 #7: Both probes -0.85 with sufficient visits and tier2_stop_reason = kRefuted -> kDead (kEngineEstimated).
        {
            StatusClassificationInput in;
            in.tier2_settled = true;
            in.problem = &problem;
            in.ctx = &(*ctx);
            in.resolved_polarity = ProblemPolarity::kLive;
            in.candidate_move = Mv(0, 0);
            in.budget_config.min_candidate_visits = 30U;
            in.tier2_stop_reason = Tier2BranchStopReason::kRefuted;
            in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, make_own(-0.85f));
            in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, make_own(-0.85f));

            const auto refuted_dead = ClassifyCandidateStatus(in);
            EXPECT_EQ(refuted_dead.status, LifeStatus::kDead);
            EXPECT_EQ(refuted_dead.evidence_level, EvidenceLevel::kEngineEstimated);

            // Contrast with unsettled stop reasons (kDepthLimit / kTimeout / kBudgetExhausted) -> kUnknown.
            for (const auto stop_r : {Tier2BranchStopReason::kDepthLimit,
                                      Tier2BranchStopReason::kTimeout,
                                      Tier2BranchStopReason::kBudgetExhausted}) {
                in.tier2_stop_reason = stop_r;
                const auto unsettled = ClassifyCandidateStatus(in);
                EXPECT_EQ(unsettled.status, LifeStatus::kUnknown);
                EXPECT_EQ(unsettled.evidence_level, EvidenceLevel::kUnresolved);
            }
        }

        // Multi-ply verified Tier-2 refutation (positive control for has_tier2_override)
        // Problem: Black target D = {(0,1),(1,0)} has 2 liberties (0,0) and (1,1).
        // B plays (0,0) leaving D={(0,0),(0,1),(1,0)} with 1 lib? Wait: B(5,5) -> W(0,0) -> B(6,6) -> W(1,1) captures D!
        // Specifically after Mv(5,5) (1-ply D still alive), PV = {Mv(5,5), Mv(0,0), Mv(6,6), Mv(1,1)} captures D -> kDead!
        {
            TsumegoProblem multi_ply;
            multi_ply.to_play = Color::kBlack;
            multi_ply.polarity = ProblemPolarity::kLive;
            multi_ply.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
            multi_ply.target_coord = Pt(0, 1);
            PlaceB(multi_ply.initial_board, 0, 1);
            PlaceB(multi_ply.initial_board, 1, 0);
            PlaceW(multi_ply.initial_board, 0, 2);
            PlaceW(multi_ply.initial_board, 1, 2);
            PlaceW(multi_ply.initial_board, 2, 0);
            PlaceW(multi_ply.initial_board, 2, 1);

            const auto mctx = AnalyzeProblemF1(multi_ply);
            ASSERT_TRUE(mctx.has_value());

            auto m_own = MakeZeroOwnership();
            m_own[Mv(0, 1).index] = 0.85f;
            m_own[Mv(1, 0).index] = 0.85f;

            StatusClassificationInput in;
            in.problem = &multi_ply;
            in.ctx = &(*mctx);
            in.resolved_polarity = ProblemPolarity::kLive;
            in.candidate_move = Mv(5, 5);
            in.pv = {Mv(5, 5), Mv(1, 1), Mv(6, 6), Mv(0, 0)};
            in.budget_config.min_candidate_visits = 30U;
            in.has_tier2_override = true;
            in.tier2_status = LifeStatus::kDead;
            in.tier2_evidence_level = EvidenceLevel::kEngineEstimated;
            in.tier2_settled = true;
            in.critical_replies_verified = true;
            in.tier2_stop_reason = Tier2BranchStopReason::kRefuted;
            in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, m_own);
            in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, m_own);

            const auto res = ClassifyCandidateStatus(in);
            EXPECT_EQ(res.status, LifeStatus::kDead);
            EXPECT_EQ(res.evidence_level, EvidenceLevel::kEngineEstimated);

            // Round-2 Review P1 #1: truncated or illegal refutation PV NEVER recovers kUnconditionalAlive!
            StatusClassificationInput truncated = in;
            truncated.pv = {Mv(5, 5), Mv(1, 1)};
            const auto trunc_res = ClassifyCandidateStatus(truncated);
            EXPECT_EQ(trunc_res.status, LifeStatus::kUnknown);
            EXPECT_EQ(trunc_res.evidence_level, EvidenceLevel::kUnresolved);
            EXPECT_FALSE(trunc_res.satisfies_target);

            StatusClassificationInput illegal_pv = in;
            illegal_pv.pv = {Mv(5, 5), Mv(1, 1), Mv(1, 1)};
            const auto bad_pv_res = ClassifyCandidateStatus(illegal_pv);
            EXPECT_EQ(bad_pv_res.status, LifeStatus::kUnknown);
            EXPECT_EQ(bad_pv_res.evidence_level, EvidenceLevel::kUnresolved);
            EXPECT_FALSE(bad_pv_res.satisfies_target);

            // Round-2 Review P1 #2: Deep Tier-2 refutation enforces required equal probe gate on ko flip!
            auto m_own_dead = MakeZeroOwnership();
            m_own_dead[Mv(0, 1).index] = -0.85f;
            m_own_dead[Mv(1, 0).index] = -0.85f;

            StatusClassificationInput ko_flipped_refute = in;
            ko_flipped_refute.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, m_own_dead);
            ko_flipped_refute.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, m_own);
            ko_flipped_refute.equal_evidence = std::nullopt;
            EXPECT_EQ(ClassifyCandidateStatus(ko_flipped_refute).status, LifeStatus::kUnknown);

            ko_flipped_refute.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 1U, m_own_dead);
            EXPECT_EQ(ClassifyCandidateStatus(ko_flipped_refute).status, LifeStatus::kUnknown);

            ko_flipped_refute.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, m_own_dead);
            const auto deep_ko_ok = ClassifyCandidateStatus(ko_flipped_refute);
            EXPECT_EQ(deep_ko_ok.status, LifeStatus::kDead);
            EXPECT_EQ(deep_ko_ok.evidence_level, EvidenceLevel::kEngineEstimated);
        }
    }
}

TEST(SekiAndMatrixTest, Round3ReviewRegressions_CarrierSekiEqualWitnessAndKoTerminalChecks) {
    // 1) ConnectedCarrierSharesDame (P1 #1):
    // 1-stone original target Pt(1, 0) connects via Mv(1, 1) to friendly {(0,1),(0,2)},
    // forming the exact 4-stone seki carrier sharing neutral dame (1, 2).
    // Ownership sampling stays on original_target_stones {(1,0)}; carrier liberties detect seki!
    {
        TsumegoProblem seki_connect = BuildCleanCornerSekiProblem();
        seki_connect.target_coord = Pt(1, 0);
        seki_connect.initial_board.black_stones.reset(Pt(1, 1));
        seki_connect.initial_board.black_stones.set(Pt(0, 2));

        const auto ctx = AnalyzeProblemF1(seki_connect);
        ASSERT_TRUE(ctx.has_value());
        ASSERT_EQ(ctx->target.original_target_stones.count(), 1U);

        auto own = BuildCleanSekiOwnership(
            /*target=*/0.88f, /*attacker_inner=*/-0.84f, /*dame=*/0.08f);
        // Set non-original carrier stone slightly higher to prove ownership mean is sampled on {(1,0)}.
        own[Mv(0, 2).index] = 0.96f;

        SurvivalTracker child = ctx->survival_tracker;
        ASSERT_TRUE(child.play(Mv(1, 1)).has_value());
        const SurvivalSnapshot child_snap = child.snapshot();
        ASSERT_EQ(child_snap.current_original_carrier_stones.count(), 4U);

        // Direct EvaluateSekiDameTrigger on 1-stone original target mask MUST detect shared dame (1,2).
        const SekiDameTriggerResult trig = EvaluateSekiDameTrigger(
            child.board(),
            ctx->target.defender_color,
            ctx->target.original_target_stones,
            own,
            SolverConfig{},
            BitMask361{},
            child_snap.current_original_carrier_stones);
        EXPECT_TRUE(trig.triggered);
        EXPECT_NEAR(trig.target_ownership_mean, 0.88, 1e-6);
        EXPECT_TRUE(trig.shared_dame_mask.test(Pt(1, 2)));

        StatusClassificationInput in;
        in.problem = &seki_connect;
        in.ctx = &(*ctx);
        in.resolved_polarity = ctx->target.resolved_polarity;
        in.candidate_move = Mv(1, 1);
        in.pv = {Mv(1, 1)};
        in.tier2_settled = true;
        in.critical_replies_verified = true;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own);
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own);

        const auto seki_res = ClassifyCandidateStatus(in);
        ASSERT_TRUE(seki_res.seki_check_result.has_value());
        EXPECT_EQ(*seki_res.seki_check_result, SekiCheckResult::kLikelySeki);
        EXPECT_EQ(seki_res.status, LifeStatus::kSeki);
        EXPECT_EQ(seki_res.evidence_level, EvidenceLevel::kEngineEstimated);
        EXPECT_FALSE(seki_res.satisfies_target);
        EXPECT_NEAR(seki_res.strict_target_ownership_mean, 0.88, 1e-6);

        // Paired positive control: 1-stone target connecting to friendly chain that forms 2 true eyes
        // along shared dame (1,5) returns kNotSeki and kUnconditionalAlive.
        TsumegoProblem two_eye_connect = BuildTwoEyeWithSharedDameProblem();
        two_eye_connect.initial_board.black_stones.reset(Pt(1, 1));
        two_eye_connect.initial_board.black_stones.set(Pt(0, 2));
        const auto te_ctx = AnalyzeProblemF1(two_eye_connect);
        ASSERT_TRUE(te_ctx.has_value());
        ASSERT_EQ(te_ctx->target.original_target_stones.count(), 1U);

        auto te_own = MakeZeroOwnership();
        for (const Coord c : {Pt(0, 1), Pt(0, 2), Pt(1, 0), Pt(1, 1), Pt(1, 2), Pt(1, 3), Pt(1, 4)}) {
            te_own[MoveOrPass::from_coord(c).index] = 0.92f;
        }
        for (const Coord c : {Pt(0, 6), Pt(1, 6), Pt(2, 0), Pt(2, 1), Pt(2, 2),
                              Pt(2, 3), Pt(2, 4), Pt(2, 5), Pt(2, 6)}) {
            te_own[MoveOrPass::from_coord(c).index] = -0.82f;
        }
        te_own[Mv(1, 5).index] = 0.04f;

        StatusClassificationInput te_in;
        te_in.problem = &two_eye_connect;
        te_in.ctx = &(*te_ctx);
        te_in.resolved_polarity = te_ctx->target.resolved_polarity;
        te_in.candidate_move = Mv(1, 1);
        te_in.pv = {Mv(1, 1), Mv(3, 7), Mv(0, 4)};
        te_in.tier2_settled = true;
        te_in.critical_replies_verified = true;
        te_in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, te_own);
        te_in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, te_own);

        const auto te_res = ClassifyCandidateStatus(te_in);
        ASSERT_TRUE(te_res.seki_check_result.has_value());
        EXPECT_EQ(*te_res.seki_check_result, SekiCheckResult::kNotSeki);
        EXPECT_EQ(te_res.status, LifeStatus::kUnconditionalAlive);
        EXPECT_EQ(te_res.evidence_level, EvidenceLevel::kEngineEstimated);
    }

    // 2) EqualChangesBaseWitness (P1 #2):
    // Under kLiveInZone, equal probe must NOT expand the 4-point base union or allow outcomes
    // sensitive to witness selection between base union and equal witness.
    {
        TsumegoProblem zone_ko;
        zone_ko.to_play = Color::kWhite;
        zone_ko.polarity = ProblemPolarity::kKill;
        zone_ko.survival_semantics = SurvivalSemantics::kLiveInZone;

        BitMask361 zone;
        zone.set(Pt(0, 0));
        zone.set(Pt(0, 1));
        zone.set(Pt(1, 0));
        zone.set(Pt(1, 1));
        zone.set(Pt(1, 2));
        zone_ko.target_zone = zone;

        // Corner B target {(0,1),(1,0),(1,1),(1,2)} with 2 empty libs (0,0),(0,2)
        PlaceB(zone_ko.initial_board, 0, 1);
        PlaceB(zone_ko.initial_board, 1, 0);
        PlaceB(zone_ko.initial_board, 1, 1);
        PlaceB(zone_ko.initial_board, 1, 2);

        // Single-ko at (0,5)/(0,4): W plays Mv(0,4) capturing B(0,5) -> simple_ko_point = (0,5)
        PlaceB(zone_ko.initial_board, 0, 3);
        PlaceB(zone_ko.initial_board, 1, 4);
        PlaceB(zone_ko.initial_board, 0, 5);
        PlaceW(zone_ko.initial_board, 0, 6);
        PlaceW(zone_ko.initial_board, 1, 5);
        PlaceW(zone_ko.initial_board, 2, 0);
        PlaceW(zone_ko.initial_board, 2, 1);
        PlaceW(zone_ko.initial_board, 2, 2);
        PlaceW(zone_ko.initial_board, 2, 3);
        PlaceW(zone_ko.initial_board, 2, 4);

        const auto ctx = AnalyzeProblemF1(zone_ko);
        ASSERT_TRUE(ctx.has_value());

        BitMask361 base_4pts;
        base_4pts.set(Pt(0, 1));
        base_4pts.set(Pt(1, 0));
        base_4pts.set(Pt(1, 1));
        base_4pts.set(Pt(1, 2));

        auto make_4pt_own = [&](float v4, float v00) {
            auto own = MakeZeroOwnership();
            for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1), Pt(1, 2)}) {
                own[MoveOrPass::from_coord(c).index] = v4;
            }
            own[Mv(0, 0).index] = v00;
            return own;
        };

        KoExchangeWitnessInput kw;
        kw.has_single_ko_witness = true;
        kw.distinct_ko_count = 1U;
        kw.first_capture_side = Color::kWhite;
        kw.first_threat_side = Color::kBlack;
        kw.exchange_delta_solver = 1.5;
        kw.answered_branch = {
            true,
            false,
            {Mv(10, 10), Mv(10, 11), Mv(0, 5)},
            "B threat -> W answers -> B recaptures ko at (0,5)"};
        kw.ignored_branch = {
            true,
            false,
            {Mv(10, 10), Mv(0, 5)},
            "B threat -> W resolves ko at (0,5)"};
        kw.unframed_ko_replay_valid = true;
        kw.ko_replay_moves = {Mv(0, 4)};

        StatusClassificationInput in;
        in.tier2_settled = true;
        in.problem = &zone_ko;
        in.ctx = &(*ctx);
        in.resolved_polarity = ProblemPolarity::kKill;
        in.candidate_move = Mv(0, 4);
        in.strict_evidence = MakeProbeEvidence(
            ProbeVariant::kStrict, 64U, make_4pt_own(-0.85f, -0.85f), {Mv(0, 4)});
        in.lenient_evidence = MakeProbeEvidence(
            ProbeVariant::kLenient, 64U, make_4pt_own(+0.85f, +0.85f), {Mv(0, 4)});
        in.ko_witness = kw;

        // Control: equal PV stays in 4-pt base union, mean = -0.520 -> kUnknown / kUnresolved.
        const auto eq_own_pull = make_4pt_own(-0.520f, -1.000f);
        in.equal_evidence = MakeProbeEvidence(
            ProbeVariant::kEqual, 64U, eq_own_pull, {Mv(0, 4)});
        const auto ctrl = ClassifyCandidateStatus(in);
        EXPECT_EQ(ctrl.witness_union_mask, base_4pts);
        ASSERT_TRUE(ctrl.equal_target_ownership_mean.has_value());
        EXPECT_NEAR(*ctrl.equal_target_ownership_mean, -0.520, 1e-6);
        EXPECT_EQ(ctrl.status, LifeStatus::kUnknown);
        EXPECT_EQ(ctrl.evidence_level, EvidenceLevel::kUnresolved);

        // Counterexample: equal PV legally plays B(0,0) adding 5th point with -1.000f
        // (5-pt mean would be -0.616 <= -0.60); MUST keep witness_union_mask at 4 points and stay kUnknown!
        in.equal_evidence = MakeProbeEvidence(
            ProbeVariant::kEqual, 64U, eq_own_pull, {Mv(0, 4), Mv(0, 0)});
        const auto expanded_blocked = ClassifyCandidateStatus(in);
        EXPECT_EQ(expanded_blocked.witness_union_mask, base_4pts);
        ASSERT_TRUE(expanded_blocked.equal_target_ownership_mean.has_value());
        EXPECT_NEAR(*expanded_blocked.equal_target_ownership_mean, -0.520, 1e-6);
        EXPECT_EQ(expanded_blocked.status, LifeStatus::kUnknown);
        EXPECT_EQ(expanded_blocked.evidence_level, EvidenceLevel::kUnresolved);

        // Reverse sensitivity counterexample: 4-pt equal mean = -0.620, 5th point = +0.200
        // (5-pt mean = -0.456 -> depends on witness selection) -> MUST stay kUnknown!
        in.equal_evidence = MakeProbeEvidence(
            ProbeVariant::kEqual, 64U, make_4pt_own(-0.620f, +0.200f), {Mv(0, 4), Mv(0, 0)});
        const auto sensitive = ClassifyCandidateStatus(in);
        EXPECT_EQ(sensitive.witness_union_mask, base_4pts);
        EXPECT_EQ(sensitive.status, LifeStatus::kUnknown);
        EXPECT_EQ(sensitive.evidence_level, EvidenceLevel::kUnresolved);

        // Paired positive control: both 4-pt and 5-pt means agree on <= -0.60 while frozen union stays 4 pts.
        in.equal_evidence = MakeProbeEvidence(
            ProbeVariant::kEqual, 64U, make_4pt_own(-0.78f, -0.85f), {Mv(0, 4), Mv(0, 0)});
        const auto stable_ok = ClassifyCandidateStatus(in);
        EXPECT_EQ(stable_ok.witness_union_mask, base_4pts);
        ASSERT_TRUE(stable_ok.equal_target_ownership_mean.has_value());
        EXPECT_NEAR(*stable_ok.equal_target_ownership_mean, -0.78, 1e-6);
        EXPECT_EQ(stable_ok.status, LifeStatus::kDefenderUnfavorableKo);
        EXPECT_EQ(stable_ok.evidence_level, EvidenceLevel::kEngineEstimated);
    }

    // 3) KoDespiteDeadTarget & UnrelatedKoThreatWithNoDelta (P1 #3):
    {
        const TsumegoProblem problem = BuildGenuineSingleKoProblem();
        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        auto make_own = [&](float val) {
            auto own = MakeZeroOwnership();
            for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1), Pt(1, 2), Pt(0, 3)}) {
                own[MoveOrPass::from_coord(c).index] = val;
            }
            return own;
        };

        KoExchangeWitnessInput fav_witness;
        fav_witness.has_single_ko_witness = true;
        fav_witness.distinct_ko_count = 1U;
        fav_witness.first_capture_side = Color::kWhite;
        fav_witness.first_threat_side = Color::kBlack;
        fav_witness.exchange_delta_solver = -1.5;
        fav_witness.answered_branch = {
            true,
            true,
            {Mv(10, 10), Mv(10, 11), Mv(0, 3)},
            "B threat -> W answers -> B recaptures ko",
            -2.0};
        fav_witness.ignored_branch = {
            true,
            true,
            {Mv(10, 10), Mv(0, 3)},
            "W ignores threat -> resolves ko",
            -1.5};
        fav_witness.unframed_ko_replay_valid = true;
        fav_witness.ko_replay_moves = {Mv(0, 2)};

        StatusClassificationInput ko_in;
        ko_in.tier2_settled = true;
        ko_in.problem = &problem;
        ko_in.ctx = &(*ctx);
        ko_in.resolved_polarity = ProblemPolarity::kKill;
        ko_in.candidate_move = Mv(0, 2);
        ko_in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, make_own(-0.85f));
        ko_in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, make_own(+0.85f));
        ko_in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(+0.78f));
        ko_in.ko_witness = fav_witness;

        // Positive control: intact defender-favorable ko passes.
        EXPECT_EQ(ClassifyCandidateStatus(ko_in).status, LifeStatus::kDefenderFavorableKo);

        // Counterexample A (KoDespiteDeadTarget): ignored_branch legally captures entire original target
        // (B plays Mv(10,11), W plays Mv(0,0) capturing all 4 target stones) -> kDead proof contradicts
        // favorable_to_defender=true -> MUST be rejected as kUnknown / kUnresolved!
        ko_in.ko_witness->ignored_branch.replay_moves = {Mv(10, 10), Mv(0, 3), Mv(10, 11), Mv(0, 0)};
        const auto dead_target_res = ClassifyCandidateStatus(ko_in);
        EXPECT_EQ(dead_target_res.status, LifeStatus::kUnknown);
        EXPECT_EQ(dead_target_res.evidence_level, EvidenceLevel::kUnresolved);

        // Counterexample B (UnrelatedKoThreatWithNoDelta):
        KoExchangeWitnessInput unfav_witness = fav_witness;
        unfav_witness.exchange_delta_solver = 2.0;
        unfav_witness.answered_branch = {
            true,
            false,
            {Mv(10, 10), Mv(10, 11), Mv(0, 3)},
            "B threat -> W answers -> B recaptures ko",
            1.5};
        unfav_witness.ignored_branch = {
            true,
            false,
            {Mv(10, 10), Mv(0, 3)},
            "W ignores threat -> captures corner",
            2.0};
        ko_in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(-0.78f));
        ko_in.ko_witness = unfav_witness;
        EXPECT_EQ(ClassifyCandidateStatus(ko_in).status, LifeStatus::kDefenderUnfavorableKo);

        // Combined unrelated far-away response (18,18) + zero delta (0.0) -> kUnknown.
        ko_in.ko_witness->answered_branch.replay_moves = {Mv(10, 10), Mv(18, 18), Mv(0, 3)};
        ko_in.ko_witness->exchange_delta_solver = 0.0;
        ko_in.ko_witness->answered_branch.exchange_delta_solver = 0.0;
        ko_in.ko_witness->ignored_branch.exchange_delta_solver = 0.0;
        EXPECT_EQ(ClassifyCandidateStatus(ko_in).status, LifeStatus::kUnknown);

        // Unrelated response (18,18) alone even with non-zero delta -> kUnknown.
        ko_in.ko_witness = unfav_witness;
        ko_in.ko_witness->answered_branch.replay_moves = {Mv(10, 10), Mv(18, 18), Mv(0, 3)};
        EXPECT_EQ(ClassifyCandidateStatus(ko_in).status, LifeStatus::kUnknown);

        // Local response (10,11) with zero exchange delta (0.0) -> kUnknown.
        ko_in.ko_witness = unfav_witness;
        ko_in.ko_witness->exchange_delta_solver = 0.0;
        ko_in.ko_witness->answered_branch.exchange_delta_solver = 0.0;
        ko_in.ko_witness->ignored_branch.exchange_delta_solver = 0.0;
        EXPECT_EQ(ClassifyCandidateStatus(ko_in).status, LifeStatus::kUnknown);
    }
}

TEST(SekiAndMatrixTest, Round4ReviewRegressions_PvReplayFailureEqualSubsetFlipAndRelatedCapture) {
    // 1) Multi-ply seki invalid PV (P1 #1):
    // Legal PV B(0,2) -> W(pass) -> B(1,1) classifies kSeki; appending illegal duplicate Mv(0,2)
    // MUST return kIndeterminate / kUnknown / kUnresolved, NEVER kUnconditionalAlive!
    {
        TsumegoProblem multi_seki = BuildCleanCornerSekiProblem();
        multi_seki.target_coord = Pt(1, 0);
        multi_seki.initial_board.black_stones.reset(Pt(1, 1));

        const auto ctx = AnalyzeProblemF1(multi_seki);
        ASSERT_TRUE(ctx.has_value());

        const auto own = BuildCleanSekiOwnership(
            /*target=*/0.88f, /*attacker_inner=*/-0.84f, /*dame=*/0.08f);

        StatusClassificationInput in;
        in.problem = &multi_seki;
        in.ctx = &(*ctx);
        in.resolved_polarity = ctx->target.resolved_polarity;
        in.candidate_move = Mv(0, 2);
        in.pv = {Mv(0, 2), MoveOrPass::pass(), Mv(1, 1)};
        in.tier2_settled = true;
        in.critical_replies_verified = true;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own);
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own);

        // Positive control: legal multi-ply PV triggers dame check and confirms kSeki.
        const auto valid_res = ClassifyCandidateStatus(in);
        ASSERT_TRUE(valid_res.seki_check_result.has_value());
        EXPECT_EQ(*valid_res.seki_check_result, SekiCheckResult::kLikelySeki);
        EXPECT_EQ(valid_res.status, LifeStatus::kSeki);
        EXPECT_EQ(valid_res.evidence_level, EvidenceLevel::kEngineEstimated);

        // Counterexample: illegal duplicate W(0,2) at end of PV must stay kIndeterminate / kUnknown!
        in.pv = {Mv(0, 2), MoveOrPass::pass(), Mv(1, 1), Mv(0, 2)};
        const auto bad_pv_res = ClassifyCandidateStatus(in);
        ASSERT_TRUE(bad_pv_res.seki_check_result.has_value());
        EXPECT_EQ(*bad_pv_res.seki_check_result, SekiCheckResult::kIndeterminate);
        EXPECT_EQ(bad_pv_res.status, LifeStatus::kUnknown);
        EXPECT_EQ(bad_pv_res.evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_FALSE(bad_pv_res.satisfies_target);
    }

    // 2) equal witness strict subset breaks strict or lenient ko flip (P1 #2):
    // Fixed 5-pt union vs 4-pt equal witness subset must verify strict <= -0.60, lenient >= +0.60,
    // and equal direction on the 4-pt subset while keeping witness_union_mask frozen at 5 pts.
    {
        TsumegoProblem zone_ko;
        zone_ko.to_play = Color::kWhite;
        zone_ko.polarity = ProblemPolarity::kKill;
        zone_ko.survival_semantics = SurvivalSemantics::kLiveInZone;

        BitMask361 zone;
        zone.set(Pt(0, 0));
        zone.set(Pt(0, 1));
        zone.set(Pt(1, 0));
        zone.set(Pt(1, 1));
        zone.set(Pt(1, 2));
        zone_ko.target_zone = zone;

        PlaceB(zone_ko.initial_board, 0, 1);
        PlaceB(zone_ko.initial_board, 1, 0);
        PlaceB(zone_ko.initial_board, 1, 1);
        PlaceB(zone_ko.initial_board, 1, 2);

        PlaceB(zone_ko.initial_board, 0, 3);
        PlaceB(zone_ko.initial_board, 1, 4);
        PlaceB(zone_ko.initial_board, 0, 5);
        PlaceW(zone_ko.initial_board, 0, 6);
        PlaceW(zone_ko.initial_board, 1, 5);
        PlaceW(zone_ko.initial_board, 2, 0);
        PlaceW(zone_ko.initial_board, 2, 1);
        PlaceW(zone_ko.initial_board, 2, 2);
        PlaceW(zone_ko.initial_board, 2, 3);
        PlaceW(zone_ko.initial_board, 2, 4);

        const auto ctx = AnalyzeProblemF1(zone_ko);
        ASSERT_TRUE(ctx.has_value());

        BitMask361 base_5pts = zone;

        auto make_5pt_own = [&](float v4, float v00) {
            auto own = MakeZeroOwnership();
            for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1), Pt(1, 2)}) {
                own[MoveOrPass::from_coord(c).index] = v4;
            }
            own[Mv(0, 0).index] = v00;
            return own;
        };

        KoExchangeWitnessInput kw;
        kw.has_single_ko_witness = true;
        kw.distinct_ko_count = 1U;
        kw.first_capture_side = Color::kWhite;
        kw.first_threat_side = Color::kBlack;
        kw.exchange_delta_solver = 1.5;
        kw.answered_branch = {
            true,
            false,
            {Mv(10, 10), Mv(10, 11), Mv(0, 5)},
            "B threat -> W answers -> B recaptures ko at (0,5)"};
        kw.ignored_branch = {
            true,
            false,
            {Mv(10, 10), Mv(0, 5)},
            "B threat -> W resolves ko at (0,5)"};
        kw.unframed_ko_replay_valid = true;
        kw.ko_replay_moves = {Mv(0, 4)};

        StatusClassificationInput in;
        in.tier2_settled = true;
        in.problem = &zone_ko;
        in.ctx = &(*ctx);
        in.resolved_polarity = ProblemPolarity::kKill;
        in.candidate_move = Mv(0, 4);
        in.ko_witness = kw;
        // 5-pt union established by lenient PV {Mv(0,4), Mv(0,0)}, while equal PV {Mv(0,4)} covers 4-pt subset.
        in.equal_evidence = MakeProbeEvidence(
            ProbeVariant::kEqual, 64U, make_5pt_own(-0.78f, -0.78f), {Mv(0, 4)});

        // Counterexample A: strict 5-pt mean = -0.616 (<= -0.60), 4-pt subset mean = -0.520 (> -0.60) -> kUnknown.
        in.strict_evidence = MakeProbeEvidence(
            ProbeVariant::kStrict, 64U, make_5pt_own(-0.520f, -1.000f), {Mv(0, 4)});
        in.lenient_evidence = MakeProbeEvidence(
            ProbeVariant::kLenient, 64U, make_5pt_own(+0.85f, +0.85f), {Mv(0, 4), Mv(0, 0)});
        const auto strict_subset_broken = ClassifyCandidateStatus(in);
        EXPECT_EQ(strict_subset_broken.witness_union_mask, base_5pts);
        EXPECT_EQ(strict_subset_broken.status, LifeStatus::kUnknown);
        EXPECT_EQ(strict_subset_broken.evidence_level, EvidenceLevel::kUnresolved);

        // Counterexample B: lenient 5-pt mean = +0.616 (>= +0.60), 4-pt subset mean = +0.520 (< +0.60) -> kUnknown.
        in.strict_evidence = MakeProbeEvidence(
            ProbeVariant::kStrict, 64U, make_5pt_own(-0.85f, -0.85f), {Mv(0, 4)});
        in.lenient_evidence = MakeProbeEvidence(
            ProbeVariant::kLenient, 64U, make_5pt_own(+0.520f, +1.000f), {Mv(0, 4), Mv(0, 0)});
        const auto lenient_subset_broken = ClassifyCandidateStatus(in);
        EXPECT_EQ(lenient_subset_broken.witness_union_mask, base_5pts);
        EXPECT_EQ(lenient_subset_broken.status, LifeStatus::kUnknown);
        EXPECT_EQ(lenient_subset_broken.evidence_level, EvidenceLevel::kUnresolved);

        // Positive control: both 5-pt union and 4-pt subset preserve ko flip and unfavorable direction.
        in.strict_evidence = MakeProbeEvidence(
            ProbeVariant::kStrict, 64U, make_5pt_own(-0.85f, -0.85f), {Mv(0, 4)});
        in.lenient_evidence = MakeProbeEvidence(
            ProbeVariant::kLenient, 64U, make_5pt_own(+0.85f, +0.85f), {Mv(0, 4), Mv(0, 0)});
        const auto both_ok = ClassifyCandidateStatus(in);
        EXPECT_EQ(both_ok.witness_union_mask, base_5pts);
        EXPECT_EQ(both_ok.status, LifeStatus::kDefenderUnfavorableKo);
        EXPECT_EQ(both_ok.evidence_level, EvidenceLevel::kEngineEstimated);
    }

    // 3) Unrelated remote capture rejected vs legitimate long-range counter-capture accepted (P1 #3):
    {
        TsumegoProblem problem = BuildGenuineSingleKoProblem();
        // Isolated Black stone at (18, 18) in atari at (18, 17), unrelated to ko threat at (10, 10).
        PlaceB(problem.initial_board, 18, 18);
        PlaceW(problem.initial_board, 17, 18);
        // White wall adjacent to threat (10, 10), attacked by B(10, 15) in atari at (10, 16) (dist 6 from threat).
        PlaceW(problem.initial_board, 10, 11);
        PlaceW(problem.initial_board, 10, 12);
        PlaceW(problem.initial_board, 10, 13);
        PlaceW(problem.initial_board, 10, 14);
        PlaceB(problem.initial_board, 10, 15);
        PlaceW(problem.initial_board, 9, 15);
        PlaceW(problem.initial_board, 11, 15);

        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value());

        auto make_own = [&](float val) {
            auto own = MakeZeroOwnership();
            for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1), Pt(1, 2), Pt(0, 3)}) {
                own[MoveOrPass::from_coord(c).index] = val;
            }
            return own;
        };

        StatusClassificationInput in;
        in.tier2_settled = true;
        in.problem = &problem;
        in.ctx = &(*ctx);
        in.resolved_polarity = ProblemPolarity::kKill;
        in.candidate_move = Mv(0, 2);
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, make_own(-0.85f));
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, make_own(+0.85f));
        in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, make_own(-0.78f));

        KoExchangeWitnessInput kw;
        kw.has_single_ko_witness = true;
        kw.distinct_ko_count = 1U;
        kw.first_capture_side = Color::kWhite;
        kw.first_threat_side = Color::kBlack;
        kw.exchange_delta_solver = 1.5;
        kw.ignored_branch = {
            true,
            false,
            {Mv(10, 10), Mv(0, 3)},
            "B threat -> W resolves ko at (0,3)"};
        kw.unframed_ko_replay_valid = true;
        kw.ko_replay_moves = {Mv(0, 2)};

        // Local answer (11, 10): adjacent to threat -> accepted.
        kw.answered_branch = {
            true,
            false,
            {Mv(10, 10), Mv(11, 10), Mv(0, 3)},
            "B threat -> W answers locally"};
        in.ko_witness = kw;
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kDefenderUnfavorableKo);

        // Unrelated empty answer (18, 16) -> rejected.
        in.ko_witness->answered_branch.replay_moves = {Mv(10, 10), Mv(18, 16), Mv(0, 3)};
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kUnknown);

        // Counterexample: W(18, 17) captures isolated B(18, 18) with no tactical relation to B(10, 10) -> rejected!
        in.ko_witness->answered_branch.replay_moves = {Mv(10, 10), Mv(18, 17), Mv(0, 3)};
        const auto remote_unrelated_cap = ClassifyCandidateStatus(in);
        EXPECT_EQ(remote_unrelated_cap.status, LifeStatus::kUnknown);
        EXPECT_EQ(remote_unrelated_cap.evidence_level, EvidenceLevel::kUnresolved);

        // Legitimate long-range counter-capture positive control: W(10, 16) (Chebyshev dist 6 from threat)
        // captures B(10, 15) bordering threatened W wall {(10,11)..(10,14)} -> accepted!
        in.ko_witness->answered_branch.replay_moves = {Mv(10, 10), Mv(10, 16), Mv(0, 3)};
        const auto tactical_counter_cap = ClassifyCandidateStatus(in);
        EXPECT_EQ(tactical_counter_cap.status, LifeStatus::kDefenderUnfavorableKo);
        EXPECT_EQ(tactical_counter_cap.evidence_level, EvidenceLevel::kEngineEstimated);
    }
}

TEST(SekiAndMatrixTest, Round5ReviewRegressions_PvEndpointProofConflictAndKoResolutionSemantics) {
    // 1) [P1-1 Direction A] Live problem: legal PV captures entire original target (kDead proof)
    // while both base probes claim +0.85 -> MUST NOT return kUnconditionalAlive (must be kUnknown).
    {
        TsumegoProblem live_prob;
        live_prob.to_play = Color::kBlack;
        live_prob.polarity = ProblemPolarity::kLive;
        live_prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        live_prob.target_coord = Pt(0, 1);
        PlaceB(live_prob.initial_board, 0, 1);
        PlaceB(live_prob.initial_board, 1, 0);
        PlaceW(live_prob.initial_board, 0, 2);
        PlaceW(live_prob.initial_board, 1, 2);
        PlaceW(live_prob.initial_board, 2, 0);
        PlaceW(live_prob.initial_board, 2, 1);

        const auto ctx = AnalyzeProblemF1(live_prob);
        ASSERT_TRUE(ctx.has_value());

        auto own_pos = MakeZeroOwnership();
        own_pos[Mv(0, 1).index] = 0.85f;
        own_pos[Mv(1, 0).index] = 0.85f;

        StatusClassificationInput in;
        in.problem = &live_prob;
        in.ctx = &(*ctx);
        in.resolved_polarity = ProblemPolarity::kLive;
        in.candidate_move = Mv(5, 5);
        // Legal 4-ply PV ending with all original target stones captured: B(5,5)->W(1,1)->B(6,6)->W(0,0)
        in.pv = {Mv(5, 5), Mv(1, 1), Mv(6, 6), Mv(0, 0)};
        in.tier2_settled = true;
        in.critical_replies_verified = true;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own_pos);
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own_pos);

        const auto conflict = ClassifyCandidateStatus(in);
        EXPECT_EQ(conflict.status, LifeStatus::kUnknown);
        EXPECT_EQ(conflict.evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_FALSE(conflict.satisfies_target);

        // Positive control: consistent -0.85/-0.85 probes classify kDead capped at kEngineEstimated.
        auto own_neg = MakeZeroOwnership();
        own_neg[Mv(0, 1).index] = -0.85f;
        own_neg[Mv(1, 0).index] = -0.85f;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own_neg);
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own_neg);
        const auto dead_ok = ClassifyCandidateStatus(in);
        EXPECT_EQ(dead_ok.status, LifeStatus::kDead);
        EXPECT_EQ(dead_ok.evidence_level, EvidenceLevel::kEngineEstimated);
    }

    // 2) [P1-1 Direction B] Kill problem: legal PV forms Benson 2-eye life (kUnconditionalAlive)
    // while both base probes claim -0.85 -> MUST NOT return kDead (must be kUnknown).
    {
        TsumegoProblem kill_prob = BuildTwoEyeWithSharedDameProblem();
        kill_prob.to_play = Color::kWhite;
        kill_prob.polarity = ProblemPolarity::kKill;
        const auto ctx = AnalyzeProblemF1(kill_prob);
        ASSERT_TRUE(ctx.has_value());

        auto own_neg = MakeZeroOwnership();
        for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1), Pt(1, 2), Pt(1, 3), Pt(1, 4)}) {
            own_neg[MoveOrPass::from_coord(c).index] = -0.85f;
        }

        StatusClassificationInput in;
        in.problem = &kill_prob;
        in.ctx = &(*ctx);
        in.resolved_polarity = ProblemPolarity::kKill;
        in.candidate_move = Mv(3, 7);
        // Legal 4-ply PV forming two Benson pass-alive true eyes at (0,0) and (0,3):
        in.pv = {Mv(3, 7), Mv(0, 2), Mv(3, 8), Mv(0, 4)};
        in.tier2_settled = true;
        in.critical_replies_verified = true;
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own_neg);
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own_neg);

        const auto conflict = ClassifyCandidateStatus(in);
        EXPECT_EQ(conflict.status, LifeStatus::kUnknown);
        EXPECT_EQ(conflict.evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_FALSE(conflict.satisfies_target);

        // Positive control: consistent +0.90/+0.90 probes classify kUnconditionalAlive capped at kEngineEstimated.
        auto own_pos = MakeZeroOwnership();
        for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1), Pt(1, 2), Pt(1, 3), Pt(1, 4)}) {
            own_pos[MoveOrPass::from_coord(c).index] = 0.90f;
        }
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own_pos);
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own_pos);
        const auto alive_ok = ClassifyCandidateStatus(in);
        EXPECT_EQ(alive_ok.status, LifeStatus::kUnconditionalAlive);
        EXPECT_EQ(alive_ok.evidence_level, EvidenceLevel::kEngineEstimated);
    }

    // 3) [P1-2] Ignored ko branch must genuinely resolve primary ko & differ from answered branch:
    {
        TsumegoProblem ko_prob = BuildGenuineSingleKoProblem();
        ko_prob.survival_semantics = SurvivalSemantics::kLiveInZone;
        BitMask361 zone;
        for (const Coord c : {Pt(0, 0), Pt(0, 1), Pt(1, 0), Pt(1, 1), Pt(1, 2), Pt(3, 2), Pt(3, 3)}) {
            zone.set(c);
        }
        ko_prob.target_zone = zone;
        // Another Black stone at (3,3) inside target_zone with W(2,3),(3,4),(4,3), in atari at (3,2).
        PlaceB(ko_prob.initial_board, 3, 3);
        PlaceW(ko_prob.initial_board, 2, 3);
        PlaceW(ko_prob.initial_board, 3, 4);
        PlaceW(ko_prob.initial_board, 4, 3);
        // Empty ko threat neighborhood (3,0), (4,1), (10,10).

        const auto ctx = AnalyzeProblemF1(ko_prob);
        ASSERT_TRUE(ctx.has_value());

        auto own_ko = [&](float val) {
            auto own = MakeZeroOwnership();
            for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1), Pt(1, 2)}) {
                own[MoveOrPass::from_coord(c).index] = val;
            }
            return own;
        };

        StatusClassificationInput in;
        in.tier2_settled = true;
        in.problem = &ko_prob;
        in.ctx = &(*ctx);
        in.resolved_polarity = ProblemPolarity::kKill;
        in.candidate_move = Mv(0, 2);
        in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, own_ko(-0.85f));
        in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, own_ko(+0.85f));
        in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, own_ko(-0.78f));

        KoExchangeWitnessInput kw;
        kw.has_single_ko_witness = true;
        kw.distinct_ko_count = 1U;
        kw.first_capture_side = Color::kWhite;
        kw.first_threat_side = Color::kBlack;
        kw.exchange_delta_solver = 1.5;
        kw.answered_branch = {
            true,
            false,
            {Mv(3, 1), Mv(3, 0), Mv(0, 3)},
            "B plays threat -> W answers -> B recaptures ko at (0,3)"};
        kw.ignored_branch = {
            true,
            false,
            {Mv(3, 1), Mv(0, 3)},
            "B plays threat -> W directly fills ko at (0,3)"};
        kw.unframed_ko_replay_valid = true;
        kw.ko_replay_moves = {Mv(0, 2)};
        in.ko_witness = kw;

        // Positive control 1: direct ko fill W(0,3) genuinely resolves primary ko.
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kDefenderUnfavorableKo);

        // Counterexample A: W(3,2) captures B(3,3) inside target_zone, yet primary ko (0,3) remains
        // immediately recapturable -> MUST be rejected (kUnknown / kUnresolved).
        in.ko_witness->ignored_branch.replay_moves = {Mv(3, 1), Mv(3, 2)};
        const auto fake_zone_cap = ClassifyCandidateStatus(in);
        EXPECT_EQ(fake_zone_cap.status, LifeStatus::kUnknown);
        EXPECT_EQ(fake_zone_cap.evidence_level, EvidenceLevel::kUnresolved);

        // Counterexample B: identical move-1 responses in answered and ignored branches -> kUnknown.
        in.ko_witness->answered_branch.replay_moves = {Mv(3, 1), Mv(3, 2), Mv(0, 3)};
        in.ko_witness->ignored_branch.replay_moves = {Mv(3, 1), Mv(3, 2), Mv(0, 3)};
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kUnknown);

        // Counterexample C: distinct move-1 moves both leaving primary ko recapturable -> kUnknown.
        in.ko_witness->answered_branch.replay_moves = {Mv(3, 1), Mv(3, 0), Mv(0, 3)};
        in.ko_witness->ignored_branch.replay_moves = {Mv(3, 1), Mv(4, 1)};
        EXPECT_EQ(ClassifyCandidateStatus(in).status, LifeStatus::kUnknown);

        // Positive control 2: non-fill ko resolution capturing a stone bordering the ko stone so
        // actual_ko_coord no longer recaptures primary_ko_pair -> accepted!
        TsumegoProblem nonfill_ko;
        nonfill_ko.to_play = Color::kWhite;
        nonfill_ko.polarity = ProblemPolarity::kKill;
        nonfill_ko.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        nonfill_ko.target_coord = Pt(4, 1);
        // Alive-ish target at (4,1)..(4,4)
        PlaceB(nonfill_ko.initial_board, 4, 1);
        PlaceB(nonfill_ko.initial_board, 4, 2);
        PlaceW(nonfill_ko.initial_board, 3, 1);
        PlaceW(nonfill_ko.initial_board, 3, 2);
        PlaceW(nonfill_ko.initial_board, 5, 1);
        PlaceW(nonfill_ko.initial_board, 5, 2);
        // Ko at (0,5)/(0,6): W(0,5) captures B(0,6); B(1,5) borders W(0,5) and is in 2 libs {(0,5),(2,5)}.
        PlaceB(nonfill_ko.initial_board, 0, 4);
        PlaceB(nonfill_ko.initial_board, 1, 5);
        PlaceB(nonfill_ko.initial_board, 0, 6);
        PlaceW(nonfill_ko.initial_board, 0, 7);
        PlaceW(nonfill_ko.initial_board, 1, 6);
        PlaceW(nonfill_ko.initial_board, 1, 4);
        // Make B(0,4) have liberty (0,3) so it is NOT captured.
        const auto nf_ctx = AnalyzeProblemF1(nonfill_ko);
        ASSERT_TRUE(nf_ctx.has_value());

        auto nf_own = MakeZeroOwnership();
        nf_own[Mv(4, 1).index] = -0.85f;
        nf_own[Mv(4, 2).index] = -0.85f;
        auto nf_own_pos = MakeZeroOwnership();
        nf_own_pos[Mv(4, 1).index] = 0.85f;
        nf_own_pos[Mv(4, 2).index] = 0.85f;

        StatusClassificationInput nf_in;
        nf_in.tier2_settled = true;
        nf_in.problem = &nonfill_ko;
        nf_in.ctx = &(*nf_ctx);
        nf_in.resolved_polarity = ProblemPolarity::kKill;
        nf_in.candidate_move = Mv(0, 5);
        nf_in.strict_evidence = MakeProbeEvidence(ProbeVariant::kStrict, 64U, nf_own);
        nf_in.lenient_evidence = MakeProbeEvidence(ProbeVariant::kLenient, 64U, nf_own_pos);
        nf_in.equal_evidence = MakeProbeEvidence(ProbeVariant::kEqual, 64U, nf_own);

        KoExchangeWitnessInput nf_kw;
        nf_kw.has_single_ko_witness = true;
        nf_kw.distinct_ko_count = 1U;
        nf_kw.first_capture_side = Color::kWhite;
        nf_kw.first_threat_side = Color::kBlack;
        nf_kw.exchange_delta_solver = 1.5;
        nf_kw.answered_branch = {
            true,
            false,
            {Mv(10, 10), Mv(10, 11), Mv(0, 6)},
            "B threat -> W answers -> B recaptures at (0,6)"};
        // Non-fill resolution: W(2,5) captures B(1,5), giving ko stone W(0,5) liberty (1,5) so B(0,6) cannot recapture!
        nf_kw.ignored_branch = {
            true,
            false,
            {Mv(10, 10), Mv(2, 5)},
            "W captures B(1,5) at (2,5), liberating ko stone W(0,5)"};
        nf_kw.unframed_ko_replay_valid = true;
        nf_kw.ko_replay_moves = {Mv(0, 5)};
        nf_in.ko_witness = nf_kw;

        EXPECT_EQ(ClassifyCandidateStatus(nf_in).status, LifeStatus::kDefenderUnfavorableKo);
    }
}

TEST(SekiAndMatrixTest, T81SekiPskDameFillMultiDameAndEyeShapeDistinction) {
    // 2. Multi-dame seki (2 shared dame points derived from BuildCleanCornerSekiProblem with
    //    target eye removed so filling either dame puts the mover into self-atari) -> kLikelySeki.
    {
        TsumegoProblem problem = BuildCleanCornerSekiProblem();
        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value()) << ctx.error().detail.reason;
        const std::vector<MoveOrPass> pv = {Mv(0, 2)};
        SekiCheckInput in;
        in.ctx = &(*ctx);
        in.framed_pv = pv;
        in.tier2_settled = true;
        in.critical_replies_verified = true;
        const SekiCheckOutcome out = CheckSekiStructure(in);
        EXPECT_EQ(out.result, SekiCheckResult::kLikelySeki) << out.reason;
    }

    // 3. Single 3-point enclosed eye counts as 1 eye (NOT 2 eyes): seki stays kLikelySeki (not kNotSeki).
    {
        TsumegoProblem problem;
        problem.to_play = Color::kBlack;
        problem.polarity = ProblemPolarity::kLive;
        problem.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        problem.target_coord = Pt(1, 0);
        BoardState& b = problem.initial_board;
        // B has a 3-point straight eye at (0,0..2) plus shares 1 dame at (0,4) with W,
        // while W also holds its own 1-point eye at (0,6) so neither side is Benson pass-alive!
        // Row 0: . . . B . W . W B
        // Row 1: B B B B W W W W B
        // Row 2: B B B B B B B B B
        PlaceB(b, 1, 0); PlaceB(b, 1, 1); PlaceB(b, 1, 2); PlaceB(b, 1, 3);
        PlaceB(b, 0, 3);
        for (uint8_t c = 0; c <= 8; ++c) PlaceB(b, 2, c);
        PlaceB(b, 1, 8);
        PlaceW(b, 0, 5); PlaceW(b, 0, 7);
        PlaceW(b, 1, 4); PlaceW(b, 1, 5); PlaceW(b, 1, 6); PlaceW(b, 1, 7);
        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value()) << ctx.error().detail.reason;
        const std::vector<MoveOrPass> pv = {Mv(0, 8)};
        SekiCheckInput in;
        in.ctx = &(*ctx);
        in.framed_pv = pv;
        in.tier2_settled = true;
        in.critical_replies_verified = true;
        const SekiCheckOutcome out = CheckSekiStructure(in);
        EXPECT_NE(out.result, SekiCheckResult::kNotSeki) << out.reason;
    }

    // 4. 1 true eye + 1 3-point eye = 2 eyes -> kNotSeki.
    {
        TsumegoProblem problem;
        problem.to_play = Color::kBlack;
        problem.polarity = ProblemPolarity::kLive;
        problem.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        problem.target_coord = Pt(1, 0);
        BoardState& b = problem.initial_board;
        // B has a 3-point eye at (0,0..2) AND a 1-point true eye at (0,4).
        PlaceB(b, 1, 0); PlaceB(b, 1, 1); PlaceB(b, 1, 2); PlaceB(b, 1, 3);
        PlaceB(b, 1, 4); PlaceB(b, 1, 5);
        PlaceB(b, 0, 3); PlaceB(b, 0, 5);
        for (uint8_t c = 0; c <= 9; ++c) {
            PlaceB(b, 2, c);
        }
        PlaceB(b, 1, 9);
        PlaceW(b, 0, 7);
        PlaceW(b, 1, 6); PlaceW(b, 1, 7); PlaceW(b, 1, 8);
        const auto ctx = AnalyzeProblemF1(problem);
        ASSERT_TRUE(ctx.has_value()) << ctx.error().detail.reason;
        const std::vector<MoveOrPass> pv = {Mv(0, 9)};
        SekiCheckInput in;
        in.ctx = &(*ctx);
        in.framed_pv = pv;
        in.tier2_settled = true;
        in.critical_replies_verified = true;
        const SekiCheckOutcome out = CheckSekiStructure(in);
        EXPECT_EQ(out.result, SekiCheckResult::kNotSeki) << out.reason;
    }

    // 5. Historical PSK blocks shared dame fill (built via clean GameHistory replay) -> kIndeterminate.
    {
        TsumegoProblem p;
        p.to_play = Color::kBlack;
        p.polarity = ProblemPolarity::kLive;
        p.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        p.history_origin = HistoryOrigin::kGameHistory;
        p.target_coord = Pt(0, 1);
        BoardState base;
        PlaceB(base, 0, 1);
        PlaceB(base, 0, 2); // <-- this layout is in history!
        PlaceB(base, 1, 0);
        for (uint8_t c = 0; c <= 6; ++c) PlaceB(base, 2, c);
        PlaceB(base, 1, 6);
        PlaceW(base, 0, 3);
        PlaceW(base, 0, 5);
        for (uint8_t c = 1; c <= 5; ++c) PlaceW(base, 1, c);
        SyncPositionHash(base);

        p.history_base_board = base;
        p.pre_moves = {
            ColoredMove{Color::kWhite, Mv(0, 0)}, // captures B{(0,1),(0,2)}
            ColoredMove{Color::kBlack, Mv(0, 1)}, // recaptures W(0,0) -> (0,0),(0,2) empty
            ColoredMove{Color::kWhite, Mv(18, 18)}, // harmless remote move so B is to play (matches kLive)
        };
        auto h = BoardHistory::from_game_replay(base, p.pre_moves);
        ASSERT_TRUE(h.has_value()) << h.error().detail.reason;
        p.initial_board = h->board();
        p.to_play = h->to_play();

        const auto ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(ctx.has_value()) << ctx.error().detail.reason;
        const std::vector<MoveOrPass> pv = {Mv(0, 6)};
        SekiCheckInput in;
        in.ctx = &(*ctx);
        in.framed_pv = pv;
        in.tier2_settled = true;
        in.critical_replies_verified = true;
        const SekiCheckOutcome out = CheckSekiStructure(in);
        EXPECT_EQ(out.result, SekiCheckResult::kIndeterminate);
        EXPECT_EQ(out.reason, "deadlock_probe_depends_on_superko");
    }
}

} // namespace
} // namespace tsumego::v1
