#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "common/board_history.hpp"
#include "common/board_state.hpp"
#include "common/sgf_codec.hpp"
#include "solver/ranker.hpp"
#include "solver/tree_distiller.hpp"
#include "topology/benson.hpp"
#include "topology/topology_analyzer.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {
namespace {

constexpr Coord Pt(uint8_t row, uint8_t col) noexcept {
    return Coord{row, col};
}

constexpr MoveOrPass Mv(uint8_t row, uint8_t col) noexcept {
    return MoveOrPass::from_coord(Pt(row, col));
}

RankerCandidateInput MakeCand(
    MoveOrPass mv,
    LifeStatus status,
    EvidenceLevel ev,
    std::optional<bool> sente = std::nullopt,
    std::optional<double> score = std::nullopt,
    std::optional<double> strict_score = std::nullopt,
    std::optional<double> lenient_score = std::nullopt,
    std::vector<MoveOrPass> pv = {},
    bool short_circuit_win = false,
    bool pv_comp = false) {
    RankerCandidateInput c;
    c.summary.move = mv;
    c.summary.status = status;
    c.summary.evidence_level = ev;
    c.summary.is_sente_solver = sente;
    c.summary.roi_score_lead_solver = score;
    if (pv.empty()) {
        c.summary.pv = {mv};
    } else {
        c.summary.pv = std::move(pv);
    }
    if (strict_score.has_value()) {
        c.roi_score_strict_solver = strict_score;
    } else if (score.has_value()) {
        c.roi_score_strict_solver = score;
    }
    if (lenient_score.has_value()) {
        c.roi_score_lenient_solver = lenient_score;
    } else if (score.has_value()) {
        c.roi_score_lenient_solver = score;
    }
    c.short_circuited_winner = short_circuit_win;
    if (pv_comp) {
        c.pv_comparability = PvComparabilitySignature{
            .comparable = true,
            .probe_signature = "strict+lenient",
            .visits_cap = 800U,
            .truncation_rule = "tier2_max_plies_4",
        };
    }
    return c;
}

RankerResult RunOrderInvarianceCheck(
    RankerInput forward_in,
    bool assert_identical_top = true) {
    auto fwd = RankCandidates(forward_in);
    EXPECT_TRUE(fwd.has_value()) << (fwd ? "" : fwd.error().reason);
    RankerInput rev_in = forward_in;
    std::reverse(rev_in.candidates.begin(), rev_in.candidates.end());
    auto rev = RankCandidates(rev_in);
    EXPECT_TRUE(rev.has_value()) << (rev ? "" : rev.error().reason);

    if (assert_identical_top && !fwd->best_moves.empty() && !rev->best_moves.empty()) {
        EXPECT_EQ(fwd->best_moves[0].move, rev->best_moves[0].move);
        EXPECT_EQ(fwd->best_status, rev->best_status);
        EXPECT_EQ(fwd->evidence_level, rev->evidence_level);
        EXPECT_EQ(fwd->goal_proving_move, rev->goal_proving_move);
        EXPECT_EQ(fwd->status_goal_achieved, rev->status_goal_achieved);
        EXPECT_EQ(fwd->root_optimality_confirmed, rev->root_optimality_confirmed);
        EXPECT_EQ(fwd->tiebreak_optimization_completed, rev->tiebreak_optimization_completed);
        EXPECT_EQ(fwd->best_moves.size(), rev->best_moves.size());
        for (std::size_t i = 0; i < fwd->best_moves.size(); ++i) {
            EXPECT_EQ(fwd->best_moves[i].move, rev->best_moves[i].move);
            EXPECT_EQ(fwd->best_moves[i].is_suboptimal, rev->best_moves[i].is_suboptimal);
        }
    }
    return *fwd;
}

TEST(RankerS1S9Test, AllFourStatusRankSequencesDisplayLabelsAndValidation) {
    // 1) kLive + kFavorableKoOverSeki
    EXPECT_GT(
        RankerStatusRank(LifeStatus::kUnconditionalAlive, ProblemPolarity::kLive, LifePreferenceOrder::kFavorableKoOverSeki),
        RankerStatusRank(LifeStatus::kDefenderFavorableKo, ProblemPolarity::kLive, LifePreferenceOrder::kFavorableKoOverSeki));
    EXPECT_GT(
        RankerStatusRank(LifeStatus::kDefenderFavorableKo, ProblemPolarity::kLive, LifePreferenceOrder::kFavorableKoOverSeki),
        RankerStatusRank(LifeStatus::kSeki, ProblemPolarity::kLive, LifePreferenceOrder::kFavorableKoOverSeki));
    EXPECT_GT(
        RankerStatusRank(LifeStatus::kSeki, ProblemPolarity::kLive, LifePreferenceOrder::kFavorableKoOverSeki),
        RankerStatusRank(LifeStatus::kDefenderUnfavorableKo, ProblemPolarity::kLive, LifePreferenceOrder::kFavorableKoOverSeki));
    EXPECT_GT(
        RankerStatusRank(LifeStatus::kDefenderUnfavorableKo, ProblemPolarity::kLive, LifePreferenceOrder::kFavorableKoOverSeki),
        RankerStatusRank(LifeStatus::kDead, ProblemPolarity::kLive, LifePreferenceOrder::kFavorableKoOverSeki));

    // 2) kLive + kSekiOverKo
    EXPECT_GT(
        RankerStatusRank(LifeStatus::kSeki, ProblemPolarity::kLive, LifePreferenceOrder::kSekiOverKo),
        RankerStatusRank(LifeStatus::kDefenderFavorableKo, ProblemPolarity::kLive, LifePreferenceOrder::kSekiOverKo));

    // 3) kKill + kFavorableKoOverSeki
    EXPECT_EQ(RankerStatusRank(LifeStatus::kDead, ProblemPolarity::kKill, LifePreferenceOrder::kFavorableKoOverSeki), 5U);
    EXPECT_EQ(RankerStatusRank(LifeStatus::kDefenderUnfavorableKo, ProblemPolarity::kKill, LifePreferenceOrder::kFavorableKoOverSeki), 4U);
    EXPECT_EQ(RankerStatusRank(LifeStatus::kSeki, ProblemPolarity::kKill, LifePreferenceOrder::kFavorableKoOverSeki), 3U);
    EXPECT_EQ(RankerStatusRank(LifeStatus::kDefenderFavorableKo, ProblemPolarity::kKill, LifePreferenceOrder::kFavorableKoOverSeki), 2U);
    EXPECT_EQ(RankerStatusRank(LifeStatus::kUnconditionalAlive, ProblemPolarity::kKill, LifePreferenceOrder::kFavorableKoOverSeki), 1U);

    // 4) kKill + kSekiOverKo: strictly reverses defender order after applying kSekiOverKo
    EXPECT_EQ(RankerStatusRank(LifeStatus::kDead, ProblemPolarity::kKill, LifePreferenceOrder::kSekiOverKo), 5U);
    EXPECT_EQ(RankerStatusRank(LifeStatus::kDefenderUnfavorableKo, ProblemPolarity::kKill, LifePreferenceOrder::kSekiOverKo), 4U);
    EXPECT_EQ(RankerStatusRank(LifeStatus::kDefenderFavorableKo, ProblemPolarity::kKill, LifePreferenceOrder::kSekiOverKo), 3U);
    EXPECT_EQ(RankerStatusRank(LifeStatus::kSeki, ProblemPolarity::kKill, LifePreferenceOrder::kSekiOverKo), 2U);
    EXPECT_EQ(RankerStatusRank(LifeStatus::kUnconditionalAlive, ProblemPolarity::kKill, LifePreferenceOrder::kSekiOverKo), 1U);
    EXPECT_EQ(RankerStatusRank(LifeStatus::kUnknown, ProblemPolarity::kKill, LifePreferenceOrder::kSekiOverKo), 0U);

    // Solver-facing label translation under kKill vs kLive
    EXPECT_EQ(RankerFormatSolverFacingLabel(LifeStatus::kDefenderUnfavorableKo, ProblemPolarity::kKill), "攻方有利劫");
    EXPECT_EQ(RankerFormatSolverFacingLabel(LifeStatus::kDefenderFavorableKo, ProblemPolarity::kLive), "守方有利劫");

    // Illegal acceptable_statuses masks and artificial/duplicate candidate validation
    TsumegoProblem problem;
    problem.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;
    problem.acceptable_statuses = 0U;
    RankerInput bad;
    bad.problem = &problem;
    bad.resolved_polarity = ProblemPolarity::kLive;
    EXPECT_FALSE(RankCandidates(bad).has_value());

    problem.acceptable_statuses = ToStatusBit(LifeStatus::kUnknown);
    EXPECT_FALSE(RankCandidates(bad).has_value());

    problem.acceptable_statuses = static_cast<LifeStatusMask>(1U << 6U);
    EXPECT_FALSE(RankCandidates(bad).has_value());

    problem.acceptable_statuses = ToStatusBit(LifeStatus::kUnconditionalAlive);
    bad.artificial_probe_moves = SinglePointMask(Pt(0, 0));
    bad.candidates = {MakeCand(Mv(0, 0), LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated)};
    EXPECT_FALSE(RankCandidates(bad).has_value());

    bad.artificial_probe_moves = BitMask361{};
    bad.candidates = {
        MakeCand(Mv(0, 1), LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated),
        MakeCand(Mv(0, 1), LifeStatus::kDead, EvidenceLevel::kEngineEstimated),
    };
    EXPECT_FALSE(RankCandidates(bad).has_value());
}

TEST(RankerS1S9Test, AllTwelveScenariosS1ThroughS9WithOrderInvariance) {
    const MoveOrPass A = Mv(1, 1);
    const MoveOrPass B = Mv(1, 2);
    const MoveOrPass C = Mv(1, 3);
    const LifeStatusMask alive_or_seki =
        ToStatusBit(LifeStatus::kUnconditionalAlive) | ToStatusBit(LifeStatus::kSeki);

    // S1: kFindSatisfyingMove + optimize=true, A=kRuleProven(Alive), B=kEngineEstimated(Alive,+1)
    {
        TsumegoProblem p;
        p.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;
        p.acceptable_statuses = alive_or_seki;
        p.optimize_sente_and_score = true;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(A, LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven, true, 0.0),
            MakeCand(B, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, 1.0),
        };
        const auto res = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res.best_moves[0].move, A);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kRuleProven);
        EXPECT_EQ(res.goal_proving_move, std::optional<MoveOrPass>{A});
        EXPECT_TRUE(res.status_goal_achieved);
        EXPECT_FALSE(res.root_optimality_confirmed);
        EXPECT_FALSE(res.best_moves[0].is_suboptimal);
        EXPECT_EQ(res.best_moves[1].evidence_level, EvidenceLevel::kEngineEstimated);
    }

    // S2a: kFindSatisfyingMove + optimize=false, A=kRuleProven(Alive), B=kEngineEstimated(Alive,+1)
    {
        TsumegoProblem p;
        p.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;
        p.acceptable_statuses = alive_or_seki;
        p.optimize_sente_and_score = false;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(A, LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven),
            MakeCand(B, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, 1.0),
        };
        const auto res = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res.best_moves[0].move, A);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kRuleProven);
        EXPECT_EQ(res.goal_proving_move, std::optional<MoveOrPass>{A});
        EXPECT_TRUE(res.status_goal_achieved);
        EXPECT_TRUE(res.root_optimality_confirmed);
        EXPECT_FALSE(res.tiebreak_optimization_completed);
    }

    // S2b (1): Early short-circuit on first arriving proving candidate (either A or B may win)
    {
        TsumegoProblem p;
        p.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;
        p.acceptable_statuses = alive_or_seki;
        p.optimize_sente_and_score = false;
        for (const MoveOrPass winner : {A, B}) {
            const MoveOrPass cancelled = (winner == A) ? B : A;
            RankerInput in;
            in.problem = &p;
            in.resolved_polarity = ProblemPolarity::kLive;
            in.root_candidates_enumerated = true;
            in.legal_root_candidate_count = 2U;
            in.candidates = {
                MakeCand(winner, LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven,
                         std::nullopt, std::nullopt, std::nullopt, std::nullopt, {}, true),
            };
            in.unchecked_candidates = {cancelled};
            const auto res = RankCandidates(in);
            ASSERT_TRUE(res.has_value());
            EXPECT_EQ(res->best_moves[0].move, winner);
            EXPECT_EQ(res->evidence_level, EvidenceLevel::kRuleProven);
            EXPECT_EQ(res->goal_proving_move, std::optional<MoveOrPass>{winner});
            EXPECT_TRUE(res->status_goal_achieved);
            EXPECT_TRUE(res->root_optimality_confirmed);
        }
    }

    // S2b (2): Both proving candidates returned -> fixed board coord ascending tiebreak regardless of arrival order
    {
        TsumegoProblem p;
        p.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;
        p.acceptable_statuses = alive_or_seki;
        p.optimize_sente_and_score = false;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(B, LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven),
            MakeCand(A, LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven),
        };
        const auto res = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res.best_moves[0].move, A);
        EXPECT_EQ(res.goal_proving_move, std::optional<MoveOrPass>{A});
        EXPECT_TRUE(res.status_goal_achieved);
        EXPECT_TRUE(res.root_optimality_confirmed);
    }

    // S3: kFindSatisfyingMove + optimize=false, A=kRuleProven(kSeki), B=unresolved/unchecked
    {
        TsumegoProblem p;
        p.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;
        p.acceptable_statuses = alive_or_seki;
        p.optimize_sente_and_score = false;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(A, LifeStatus::kSeki, EvidenceLevel::kRuleProven),
            MakeCand(B, LifeStatus::kUnknown, EvidenceLevel::kUnresolved),
        };
        const auto res = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res.best_moves[0].move, A);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kRuleProven);
        EXPECT_EQ(res.goal_proving_move, std::optional<MoveOrPass>{A});
        EXPECT_TRUE(res.status_goal_achieved);
        EXPECT_FALSE(res.root_optimality_confirmed);
        EXPECT_EQ(res.unresolved_moves.size(), 1U);
    }

    // S4: kFindBestStatus + optimize=true, A=kRuleProven(Alive,0), B=kEngineEstimated(Alive,+1)
    {
        TsumegoProblem p;
        p.objective_mode = QueryObjectiveMode::kFindBestStatus;
        p.optimize_sente_and_score = true;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(A, LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven, true, 0.0),
            MakeCand(B, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, 1.0),
        };
        const auto res = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res.best_moves[0].move, B);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kEngineEstimated); // Mirrors B
        EXPECT_EQ(res.goal_proving_move, std::optional<MoveOrPass>{A});  // Points to proven A
        EXPECT_TRUE(res.status_goal_achieved);
        EXPECT_FALSE(res.root_optimality_confirmed);
        EXPECT_EQ(res.best_moves[1].move, A);
        EXPECT_EQ(res.best_moves[1].evidence_level, EvidenceLevel::kRuleProven);
    }

    // S5a / S5b: A=kRuleProven(Alive), B=unresolved (timeout) under optimize=false vs optimize=true
    for (const bool opt : {false, true}) {
        TsumegoProblem p;
        p.objective_mode = QueryObjectiveMode::kFindBestStatus;
        p.optimize_sente_and_score = opt;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(A, LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven, true, 0.0),
            MakeCand(B, LifeStatus::kUnknown, EvidenceLevel::kUnresolved),
        };
        const auto res = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res.best_moves[0].move, A);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kRuleProven);
        EXPECT_EQ(res.goal_proving_move, std::optional<MoveOrPass>{A});
        EXPECT_TRUE(res.status_goal_achieved);
        EXPECT_FALSE(res.all_candidates_evaluated);
        EXPECT_EQ(res.root_optimality_confirmed, !opt);
    }

    // S6: kFindBestStatus + optimize=false, pure engine estimates
    {
        TsumegoProblem p;
        p.objective_mode = QueryObjectiveMode::kFindBestStatus;
        p.optimize_sente_and_score = false;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(A, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated),
            MakeCand(B, LifeStatus::kSeki, EvidenceLevel::kEngineEstimated),
        };
        const auto res1 = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res1.best_moves[0].move, A);
        EXPECT_EQ(res1.evidence_level, EvidenceLevel::kEngineEstimated);
        EXPECT_EQ(res1.goal_proving_move, std::nullopt);
        EXPECT_FALSE(res1.status_goal_achieved);
        EXPECT_FALSE(res1.root_optimality_confirmed);
        EXPECT_TRUE(res1.all_candidates_evaluated);

        // Both Alive -> smaller coordinate B < C if A=B, B=C
        in.candidates = {
            MakeCand(B, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated),
            MakeCand(C, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated),
        };
        const auto res2 = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res2.best_moves[0].move, B);
    }

    // S7a: kFindSatisfyingMove + optimize=false, acceptable={Alive, Seki}, A=kSeki vs B=kDefenderFavorableKo
    {
        TsumegoProblem p;
        p.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;
        p.acceptable_statuses = alive_or_seki;
        p.optimize_sente_and_score = false;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(A, LifeStatus::kSeki, EvidenceLevel::kEngineEstimated),
            MakeCand(B, LifeStatus::kDefenderFavorableKo, EvidenceLevel::kEngineEstimated),
        };
        const auto res1 = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res1.best_moves[0].move, A);
        EXPECT_TRUE(res1.best_moves[0].satisfies_target);
        EXPECT_EQ(res1.goal_proving_move, std::nullopt);
        EXPECT_FALSE(res1.status_goal_achieved);
        EXPECT_FALSE(res1.root_optimality_confirmed);

        // Both kSeki -> smaller coord
        in.candidates = {
            MakeCand(C, LifeStatus::kSeki, EvidenceLevel::kEngineEstimated),
            MakeCand(B, LifeStatus::kSeki, EvidenceLevel::kEngineEstimated),
        };
        const auto res2 = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res2.best_moves[0].move, B);
    }

    // S7b: kFindSatisfyingMove + optimize=false, acceptable={kSeki}, A=kRuleProven(Alive), B=unresolved
    {
        TsumegoProblem p;
        p.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;
        p.acceptable_statuses = ToStatusBit(LifeStatus::kSeki);
        p.optimize_sente_and_score = false;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(A, LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven),
            MakeCand(B, LifeStatus::kUnknown, EvidenceLevel::kUnresolved),
        };
        const auto res = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res.best_moves[0].move, A);
        EXPECT_FALSE(res.best_moves[0].satisfies_target);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kRuleProven); // Preserved, never downgraded
        EXPECT_EQ(res.goal_proving_move, std::nullopt);
        EXPECT_FALSE(res.status_goal_achieved);
        EXPECT_FALSE(res.root_optimality_confirmed);
    }

    // S8: kFindBestStatus + optimize=true, no rule proof: A=(Alive,gote,0), B=(Alive,sente,+1)
    {
        TsumegoProblem p;
        p.objective_mode = QueryObjectiveMode::kFindBestStatus;
        p.optimize_sente_and_score = true;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(A, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, false, 0.0),
            MakeCand(B, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, 1.0),
        };
        const auto res = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res.best_moves[0].move, B);
        EXPECT_EQ(res.evidence_level, EvidenceLevel::kEngineEstimated);
        EXPECT_EQ(res.goal_proving_move, std::nullopt);
        EXPECT_FALSE(res.status_goal_achieved);
        EXPECT_TRUE(res.all_candidates_evaluated);
        EXPECT_FALSE(res.root_optimality_confirmed);
    }

    // S9: kFindSatisfyingMove + optimize=true, no satisfying proof:
    // A=(Seki,sente,+1) [ok], B=(Seki,gote,0) [ok], C=(Ko,sente,+3) [not acceptable]
    {
        TsumegoProblem p;
        p.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;
        p.acceptable_statuses = alive_or_seki;
        p.optimize_sente_and_score = true;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 3U;
        in.candidates = {
            MakeCand(A, LifeStatus::kSeki, EvidenceLevel::kEngineEstimated, true, 1.0),
            MakeCand(B, LifeStatus::kSeki, EvidenceLevel::kEngineEstimated, false, 0.0),
            MakeCand(C, LifeStatus::kDefenderFavorableKo, EvidenceLevel::kEngineEstimated, true, 3.0),
        };
        const auto res = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res.best_moves[0].move, A);
        EXPECT_EQ(res.best_moves[1].move, B);
        EXPECT_EQ(res.best_moves[2].move, C);
        EXPECT_EQ(res.goal_proving_move, std::nullopt);
        EXPECT_FALSE(res.status_goal_achieved);
        EXPECT_FALSE(res.root_optimality_confirmed);
    }
}

TEST(RankerS1S9Test, SuboptimalFlagWholeGroupSkipsAndWp4RoiConflictPolicy) {
    const MoveOrPass A = Mv(2, 1);
    const MoveOrPass B = Mv(2, 2);
    const MoveOrPass C = Mv(2, 3);

    // 1) Suboptimal marking (> suboptimal_score_gap = 0.60), exact 0.60 boundary stays optimal
    {
        TsumegoProblem p;
        p.optimize_sente_and_score = true;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.suboptimal_score_gap = 0.60;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 3U;
        in.candidates = {
            MakeCand(A, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, 4.0),
            MakeCand(B, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, 3.4), // diff = 0.60
            MakeCand(C, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, 3.3), // diff = 0.70 > 0.60
        };
        const auto res = RunOrderInvarianceCheck(in);
        EXPECT_FALSE(res.best_moves[0].is_suboptimal);
        EXPECT_FALSE(res.best_moves[1].is_suboptimal);
        EXPECT_TRUE(res.best_moves[2].is_suboptimal);
        EXPECT_TRUE(res.tiebreak_optimization_completed);
    }

    // 2) Missing is_sente_solver on any member skips sente key for the entire group
    {
        TsumegoProblem p;
        p.optimize_sente_and_score = true;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(A, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, std::nullopt, 5.0),
            MakeCand(B, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, 2.0),
        };
        const auto res = RunOrderInvarianceCheck(in);
        // Sente skipped across group, so higher score A(+5) still beats B(+2);
        // tiebreak_optimization_completed is false because top group skipped a metric.
        EXPECT_EQ(res.best_moves[0].move, A);
        EXPECT_FALSE(res.tiebreak_optimization_completed);
    }

    // 3) Missing roi_score_lead_solver on any member skips score key and marks zero is_suboptimal
    {
        TsumegoProblem p;
        p.optimize_sente_and_score = true;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(A, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, 5.0,
                     5.0, 5.0, {A, Mv(5, 5), Mv(5, 6)}, false, true),
            MakeCand(B, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, std::nullopt,
                     std::nullopt, std::nullopt, {B}, false, true),
        };
        const auto res = RunOrderInvarianceCheck(in);
        // Comparable shorter PV B wins once score key is whole-group skipped
        EXPECT_EQ(res.best_moves[0].move, B);
        EXPECT_FALSE(res.best_moves[0].is_suboptimal);
        EXPECT_FALSE(res.best_moves[1].is_suboptimal);
        EXPECT_FALSE(res.tiebreak_optimization_completed);
    }

    // 4) Non-comparable PV signature skips PV length key for whole slice and falls back to coord asc
    {
        TsumegoProblem p;
        p.optimize_sente_and_score = true;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        RankerCandidateInput c_b = MakeCand(
            B, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, 4.0,
            4.0, 4.0, {B, Mv(5, 5), Mv(5, 6)}, false, true);
        RankerCandidateInput c_a = MakeCand(
            A, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, 4.0,
            4.0, 4.0, {A}, false, false); // Not comparable!
        in.candidates = {c_b, c_a};
        const auto res = RunOrderInvarianceCheck(in);
        EXPECT_EQ(res.best_moves[0].move, A);
    }

    // 5) WP-4 ROI local score lead calculation: fixed M excludes artificial points, kLive=+4 vs kKill=-4,
    // missing ownership tensor -> std::nullopt + non-empty missing_metric_reason.
    {
        BitMask361 roi;
        roi.set(Pt(0, 0));
        roi.set(Pt(0, 1));
        roi.set(Pt(0, 2)); // Artificial point inside bounding box -> MUST be excluded from M
        BitMask361 art = SinglePointMask(Pt(0, 2));

        std::array<float, kBoardIntersections> own_strict{};
        own_strict.fill(0.0f);
        own_strict[Mv(0, 0).index] = 1.5f;
        own_strict[Mv(0, 1).index] = 1.5f;
        own_strict[Mv(0, 2).index] = 99.0f; // Artificial stone must be ignored!

        std::array<float, kBoardIntersections> own_lenient{};
        own_lenient.fill(0.0f);
        own_lenient[Mv(0, 0).index] = 2.5f;
        own_lenient[Mv(0, 1).index] = 2.5f;
        own_lenient[Mv(0, 2).index] = -99.0f;

        const auto live_calc = ComputeRoiScoreLeadSolver(
            roi, art, ProblemPolarity::kLive,
            std::span<const float, kBoardIntersections>(own_strict),
            std::span<const float, kBoardIntersections>(own_lenient));
        ASSERT_TRUE(live_calc.roi_score_strict_solver.has_value());
        ASSERT_TRUE(live_calc.roi_score_lenient_solver.has_value());
        ASSERT_TRUE(live_calc.roi_score_lead_solver.has_value());
        EXPECT_DOUBLE_EQ(*live_calc.roi_score_strict_solver, 3.0);
        EXPECT_DOUBLE_EQ(*live_calc.roi_score_lenient_solver, 5.0);
        EXPECT_DOUBLE_EQ(*live_calc.roi_score_lead_solver, 4.0);
        EXPECT_FALSE(live_calc.missing_metric_reason.has_value());

        const auto kill_calc = ComputeRoiScoreLeadSolver(
            roi, art, ProblemPolarity::kKill,
            std::span<const float, kBoardIntersections>(own_strict),
            std::span<const float, kBoardIntersections>(own_lenient));
        ASSERT_TRUE(kill_calc.roi_score_lead_solver.has_value());
        EXPECT_DOUBLE_EQ(*kill_calc.roi_score_strict_solver, -3.0);
        EXPECT_DOUBLE_EQ(*kill_calc.roi_score_lenient_solver, -5.0);
        EXPECT_DOUBLE_EQ(*kill_calc.roi_score_lead_solver, -4.0);

        const auto missing_calc = ComputeRoiScoreLeadSolver(
            roi, art, ProblemPolarity::kLive,
            std::span<const float, kBoardIntersections>(own_strict),
            std::nullopt);
        EXPECT_FALSE(missing_calc.roi_score_lenient_solver.has_value());
        EXPECT_FALSE(missing_calc.roi_score_lead_solver.has_value());
        ASSERT_TRUE(missing_calc.missing_metric_reason.has_value());
        EXPECT_FALSE(missing_calc.missing_metric_reason->empty());
    }

    // 6) WP-4 probe-order reversal conflict sample:
    // A: strict=5.0, lenient=1.0 -> mean=3.0 (larger coord C)
    // B: strict=2.0, lenient=2.6 -> mean=2.3 (smaller coord A)
    // Under kUseMean: C wins on mean (3.0 > 2.3).
    // Under kSkipScoreKeyOnConflict: score key skipped across whole subgroup -> smaller coord A wins,
    // is_suboptimal=false, and tiebreak_optimization_completed=false.
    {
        TsumegoProblem p;
        p.optimize_sente_and_score = true;
        RankerInput in;
        in.problem = &p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(C, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, 3.0, 5.0, 1.0),
            MakeCand(A, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated, true, 2.3, 2.0, 2.6),
        };

        in.roi_tiebreak_conflict_policy = RoiTiebreakConflictPolicy::kUseMean;
        const auto mean_res = RunOrderInvarianceCheck(in);
        EXPECT_EQ(mean_res.best_moves[0].move, C);
        EXPECT_FALSE(mean_res.score_tiebreak_skipped_due_to_conflict);
        EXPECT_TRUE(mean_res.best_moves[1].is_suboptimal);
        EXPECT_TRUE(mean_res.tiebreak_optimization_completed);

        in.roi_tiebreak_conflict_policy = RoiTiebreakConflictPolicy::kSkipScoreKeyOnConflict;
        const auto skip_res = RunOrderInvarianceCheck(in);
        EXPECT_EQ(skip_res.best_moves[0].move, A);
        EXPECT_TRUE(skip_res.score_tiebreak_skipped_due_to_conflict);
        EXPECT_FALSE(skip_res.best_moves[0].is_suboptimal);
        EXPECT_FALSE(skip_res.best_moves[1].is_suboptimal);
        EXPECT_FALSE(skip_res.tiebreak_optimization_completed);
    }

    // 7) Strict weak ordering + full 6-permutation order invariance across sub-epsilon steps:
    // {0.0, 2^-24, 2^-23} and within-epsilon {0.0, 5e-10, 1e-9} must each yield one unique order.
    for (const double step : {0x1p-24, 5e-10}) {
        TsumegoProblem p;
        p.optimize_sente_and_score = true;
        const std::array<MoveOrPass, 3> base_moves{Mv(0, 3), Mv(1, 3), Mv(2, 3)};
        const std::array<double, 3> scores{0.0, step, 2.0 * step};
        std::array<int, 3> perm{0, 1, 2};
        std::vector<MoveOrPass> first_order;
        do {
            RankerInput in;
            in.problem = &p;
            in.resolved_polarity = ProblemPolarity::kLive;
            in.root_candidates_enumerated = true;
            in.legal_root_candidate_count = 3U;
            for (const int idx : perm) {
                in.candidates.push_back(MakeCand(
                    base_moves[static_cast<std::size_t>(idx)],
                    LifeStatus::kUnconditionalAlive,
                    EvidenceLevel::kEngineEstimated,
                    false,
                    scores[static_cast<std::size_t>(idx)]));
            }
            const auto res = RankCandidates(in);
            ASSERT_TRUE(res.has_value()) << res.error().reason;
            ASSERT_EQ(res->best_moves.size(), 3U);
            std::vector<MoveOrPass> cur_order{
                res->best_moves[0].move,
                res->best_moves[1].move,
                res->best_moves[2].move,
            };
            if (first_order.empty()) {
                first_order = cur_order;
            } else {
                EXPECT_EQ(cur_order, first_order);
            }
        } while (std::next_permutation(perm.begin(), perm.end()));
    }
}

TEST(RankerS1S9Test, TreeDistillerInputSha256AndT03TrajectorySerialization) {
    // 1) Root-terminal SGF: corner-two-eyes (SQ only, zero child variations, never fabricates pass)
    {
        TsumegoProblem root_alive;
        root_alive.to_play = Color::kBlack;
        root_alive.polarity = ProblemPolarity::kLive;
        root_alive.target_coord = Pt(1, 2);
        for (const Coord c : {Pt(0, 0), Pt(0, 1), Pt(0, 2), Pt(0, 3), Pt(0, 4),
                              Pt(1, 0), Pt(1, 2), Pt(1, 4),
                              Pt(2, 0), Pt(2, 1), Pt(2, 2), Pt(2, 3), Pt(2, 4)}) {
            root_alive.initial_board.black_stones.set(c);
        }
        const auto root_res = EvaluateRootProblem(root_alive);
        ASSERT_TRUE(root_res.has_value());
        ASSERT_TRUE(root_res->terminal_report.has_value());

        const auto serialized_sgf = SerializeSgf(root_res->terminal_report->solution_sgf);
        ASSERT_TRUE(serialized_sgf.has_value());
        const auto reparsed = ParseSgf(*serialized_sgf);
        ASSERT_TRUE(reparsed.has_value());
        EXPECT_TRUE(reparsed->root.children.empty());
        EXPECT_FALSE(reparsed->root.squares.empty());

        const auto input_sha = ComputeProblemInputSha256(root_alive);
        ASSERT_TRUE(input_sha.has_value());
        EXPECT_EQ(input_sha->size(), 64U);

        // Unresolved polarity in DistillSolutionSgf must emit polarity=unresolved (never kLive/kKill).
        const SgfTree unres_sgf = DistillSolutionSgf(TreeDistillerInput{
            .problem = &root_alive,
            .resolved_polarity = std::nullopt,
            .best_status = LifeStatus::kUnknown,
            .evidence_level = EvidenceLevel::kUnresolved,
            .stop_reason = StopReason::kAmbiguousGoal,
        });
        EXPECT_NE(unres_sgf.game_comment.find("polarity=unresolved"), std::string::npos);
        EXPECT_NE(unres_sgf.root.comment.find("polarity=unresolved"), std::string::npos);
        EXPECT_EQ(unres_sgf.game_comment.find("polarity=kLive"), std::string::npos);
        EXPECT_EQ(unres_sgf.root.comment.find("polarity=kKill"), std::string::npos);
    }

    // 2) Artificial/unmappable PV truncation + T0.3 TrajectoryRecord JSON export (incl. single_step_refill normalization)
    TsumegoProblem prob;
    prob.to_play = Color::kBlack;
    prob.polarity = ProblemPolarity::kLive;
    prob.history_origin = HistoryOrigin::kGameHistory;
    prob.history_base_board = BoardState{};
    prob.history_base_board->black_stones.set(Pt(1, 1));
    prob.history_base_board->black_stones.set(Pt(1, 2));
    prob.history_base_board->black_stones.set(Pt(2, 1));
    prob.pre_moves = {
        ColoredMove{.color = Color::kBlack, .move = Mv(1, 3)},
        ColoredMove{.color = Color::kWhite, .move = Mv(2, 2)},
    };
    prob.initial_board = *prob.history_base_board;
    prob.initial_board.black_stones.set(Pt(1, 3));
    prob.initial_board.white_stones.set(Pt(2, 2));
    prob.target_coord = Pt(1, 1);

    const auto ctx = AnalyzeProblemF1(prob);
    ASSERT_TRUE(ctx.has_value());

    const MoveOrPass art_move = Mv(15, 15);
    const BitMask361 art_mask = SinglePointMask(art_move.to_coord());

    MoveEvalSummary best_mv;
    best_mv.move = Mv(0, 1);
    best_mv.status = LifeStatus::kUnconditionalAlive;
    best_mv.evidence_level = EvidenceLevel::kRuleProven;
    best_mv.satisfies_target = true;
    best_mv.solver_facing_label = "守方净活";
    // PV contains artificial stone at ply 3 -> must truncate at ply 2 cleanly!
    best_mv.pv = {Mv(0, 1), Mv(3, 3), art_move};

    Tier2BranchRecord refuted_branch;
    refuted_branch.root_candidate = Mv(0, 0);
    refuted_branch.reached_plies = 2U;
    refuted_branch.branch_stop_reason = Tier2BranchStopReason::kRefuted;
    refuted_branch.line = {
        ColoredMove{.color = Color::kBlack, .move = Mv(0, 0)},
        ColoredMove{.color = Color::kWhite, .move = Mv(2, 0)},
    };

    const std::array<MoveEvalSummary, 1> best_arr{best_mv};
    const std::array<Tier2BranchRecord, 1> br_arr{refuted_branch};

    SgfTree distilled = DistillSolutionSgf(TreeDistillerInput{
        .problem = &prob,
        .ctx = &(*ctx),
        .resolved_polarity = ProblemPolarity::kLive,
        .best_status = LifeStatus::kUnconditionalAlive,
        .evidence_level = EvidenceLevel::kRuleProven,
        .goal_proving_move = Mv(0, 1),
        .status_goal_achieved = true,
        .root_optimality_confirmed = false,
        .stop_reason = StopReason::kRuleTerminated,
        .artificial_probe_moves = art_mask,
        .best_moves = best_arr,
        .tier2_branches = br_arr,
    });
    const auto sgf_text = SerializeSgf(distilled);
    ASSERT_TRUE(sgf_text.has_value());
    const auto reparsed = ParseSgf(*sgf_text);
    ASSERT_TRUE(reparsed.has_value());
    // Main line stopped before artificial (15,15) -> depth 2 (0,1)->(3,3)
    ASSERT_EQ(reparsed->root.children.size(), 2U);
    EXPECT_EQ(reparsed->root.children[0].children.size(), 1U);
    EXPECT_TRUE(reparsed->root.children[0].children[0].children.empty());
    EXPECT_NE(reparsed->root.children[0].children[0].comment.find("truncated"), std::string::npos);

    SolveReport report;
    report.resolved_polarity = ProblemPolarity::kLive;
    report.best_status = LifeStatus::kUnconditionalAlive;
    report.evidence_level = EvidenceLevel::kRuleProven;
    report.goal_proving_move = Mv(0, 1);
    report.status_goal_achieved = true;
    report.stop_reason = StopReason::kRuleTerminated;
    report.history_assumption = HistoryAssumption::kVerifiedHistory;
    report.best_moves = {best_mv};
    report.budget_stats.root_probe_queries = 1U;
    report.budget_stats.focus_and_refill_queries = 1U;
    report.budget_stats.unchecked_candidates = {Mv(17, 17)};
    report.solution_sgf = distilled;
    report.flywheel_record.problem_id = "history-distill-001";
    report.flywheel_record.legal_root_candidate_count = 2U;
    report.flywheel_record.root_candidates_enumerated = true;
    report.flywheel_record.tier2_branches = {refuted_branch};

    QueryExportMetadata q1;
    q1.diagnostic = QueryDiagnosticRecord{"q1", "root_probe", "strict", -2.5, 400U, 5U, "converged", false};
    q1.history_path = prob.pre_moves;
    q1.max_visits_requested = 800U;
    QueryExportMetadata q2;
    q2.diagnostic = QueryDiagnosticRecord{"q2", "single_step_refill", "lenient", 2.5, 50U, 3U, "converged", false};
    q2.history_path = prob.pre_moves;
    q2.history_path.push_back(ColoredMove{.color = Color::kBlack, .move = Mv(0, 1)});
    q2.max_visits_requested = 800U;

    CandidateTraceSource cts;
    cts.metadata.summary = best_mv;
    cts.metadata.missing_metric_reason = "rule_proven_without_engine_metrics";
    cts.proof_or_probe_source = "original_board_rule_proof";
    cts.visits_strict = 400U;
    cts.visits_lenient = 400U;

    const auto json_str = SerializeTrajectoryRecordJson(TrajectoryExportInput{
        .problem = &prob,
        .ctx = &(*ctx),
        .report = &report,
        .problem_id = "history-distill-001",
        .manifest_sha256 = std::string(64U, 'a'),
        .entered_move_selection = true,
        .seki_check_reason = "not_triggered",
        .candidate_sources = {cts},
        .unchecked_entries = {UncheckedCandidateEntry{.move = Mv(17, 17), .reason = UncheckedReason::kOutsideRoi}},
        .query_exports = {q1, q2},
    });
    ASSERT_TRUE(json_str.has_value()) << json_str.error().reason;

    const nlohmann::json parsed = nlohmann::json::parse(*json_str);
    EXPECT_EQ(parsed.at("schema_version"), 1);
    EXPECT_EQ(parsed.at("query_diagnostics").at(1).at("stage"), "focus_refill");
    EXPECT_EQ(parsed.at("unchecked_candidates").at(0).at("reason"), "outside_roi");
    EXPECT_EQ(parsed.at("goal_proving_move"), "ba");
    EXPECT_FALSE(parsed.at("best_moves").at(0).at("missing_metric_reason").is_null());

    // 3) Pinned cross-language input_sha256 vector matching bench/scripts/tests/test_trace_contract.py
    {
        TsumegoProblem pinned;
        pinned.to_play = Color::kBlack;
        pinned.polarity = ProblemPolarity::kLive;
        pinned.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        pinned.history_origin = HistoryOrigin::kGameHistory;
        pinned.history_base_board = BoardState{};
        for (const Coord c : {Pt(1, 1), Pt(1, 2), Pt(2, 1)}) { // bb, cb, bc
            pinned.history_base_board->black_stones.set(c);
        }
        pinned.pre_moves = {
            ColoredMove{.color = Color::kBlack, .move = Mv(1, 3)}, // db
            ColoredMove{.color = Color::kWhite, .move = Mv(2, 2)}, // cc
        };
        pinned.initial_board = *pinned.history_base_board;
        pinned.initial_board.black_stones.set(Pt(1, 3));
        pinned.initial_board.white_stones.set(Pt(2, 2));
        pinned.target_coord = Pt(1, 1); // bb
        BitMask361 tz;
        for (const Coord c : {Pt(1, 1), Pt(1, 2), Pt(2, 1), Pt(1, 3),
                              Pt(1, 0), Pt(0, 2), Pt(2, 3), Pt(3, 1)}) { // bb,cb,bc,db,ab,ca,dc,bd
            tz.set(c);
        }
        pinned.target_zone = tz;

        const auto sha = ComputeProblemInputSha256(pinned);
        ASSERT_TRUE(sha.has_value()) << sha.error().reason;
        EXPECT_EQ(*sha, "c4b0c29f0816d54dc460192dc57c13abf799fbe6ffa3b74c3f629e0e883f6512");
    }

    // 4) Hardened Ranker checks: engine-estimated competitor blocks root_optimality_confirmed under optimize=true;
    // two proving candidates stay coord-ordered even when unchecked exists; invalid gap / overlap rejected.
    {
        TsumegoProblem opt_p;
        opt_p.objective_mode = QueryObjectiveMode::kFindBestStatus;
        opt_p.optimize_sente_and_score = true;
        RankerInput in;
        in.problem = &opt_p;
        in.resolved_polarity = ProblemPolarity::kLive;
        in.root_candidates_enumerated = true;
        in.legal_root_candidate_count = 2U;
        in.candidates = {
            MakeCand(Mv(3, 1), LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven, true, 0.0),
            MakeCand(Mv(3, 2), LifeStatus::kDead, EvidenceLevel::kEngineEstimated, true, 0.0),
        };
        const auto est_comp = RunOrderInvarianceCheck(in);
        EXPECT_TRUE(est_comp.all_candidates_evaluated);
        EXPECT_FALSE(est_comp.root_optimality_confirmed);

        in.candidates[1] = MakeCand(Mv(3, 2), LifeStatus::kDead, EvidenceLevel::kRuleProven, true, 0.0);
        const auto proven_comp = RunOrderInvarianceCheck(in);
        EXPECT_TRUE(proven_comp.root_optimality_confirmed);

        // Two proving moves under !optimize_sente_and_score with an unchecked sibling: coord asc invariance holds
        TsumegoProblem sat_p;
        sat_p.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;
        sat_p.acceptable_statuses =
            ToStatusBit(LifeStatus::kUnconditionalAlive) | ToStatusBit(LifeStatus::kSeki);
        sat_p.optimize_sente_and_score = false;
        RankerInput two_prov;
        two_prov.problem = &sat_p;
        two_prov.resolved_polarity = ProblemPolarity::kLive;
        two_prov.root_candidates_enumerated = true;
        two_prov.legal_root_candidate_count = 3U;
        two_prov.candidates = {
            MakeCand(Mv(3, 2), LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven,
                     std::nullopt, std::nullopt, std::nullopt, std::nullopt, {}, true),
            MakeCand(Mv(3, 1), LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven),
        };
        two_prov.unchecked_candidates = {Mv(3, 3)};
        const auto det_res = RunOrderInvarianceCheck(two_prov);
        EXPECT_EQ(det_res.best_moves[0].move, Mv(3, 1));
        EXPECT_EQ(det_res.goal_proving_move, std::optional<MoveOrPass>{Mv(3, 1)});

        // Reject negative / NaN suboptimal_score_gap and overlapping unchecked_candidates
        RankerInput bad_gap = two_prov;
        bad_gap.suboptimal_score_gap = -0.1;
        EXPECT_FALSE(RankCandidates(bad_gap).has_value());
        bad_gap.suboptimal_score_gap = std::numeric_limits<double>::quiet_NaN();
        EXPECT_FALSE(RankCandidates(bad_gap).has_value());

        RankerInput overlap = two_prov;
        overlap.unchecked_candidates.push_back(Mv(3, 1));
        EXPECT_FALSE(RankCandidates(overlap).has_value());
    }
}

TEST(RankerS1S9Test, KoThreatPlacementInferenceAndDigestTamperRejection) {
    // 1) All template families across D4 orientations (edges 0..3 -> orients 0, 6, 5, 1 + mirrored + interior 0, 5)
    // reconstruct point-for-point for both Black and White owners.
    struct Case {
        Expected<KoThreatSlot, KoThreatBankError> slot_res;
        std::optional<uint8_t> expected_orient;
    };
    std::vector<Case> cases;
    for (const Color owner : {Color::kBlack, Color::kWhite}) {
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 0U, 8U, 4U, 9U, 2U), 0U});
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 1U, 2U, 4U, 9U, 2U), 6U});
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 2U, 0U, 4U, 9U, 2U), 5U});
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 3U, 2U, 4U, 9U, 2U), 1U});
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 0U, 2U, 6U, 7U, 3U), 0U});
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 2U, 3U, 8U, 5U, 4U), 5U});
        // Full D4 0..7 coverage across edge_courtyard_e*_m* and interior_courtyard
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 0U, 2U, 5U, 9U, 0U), 0U});
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 3U, 2U, 5U, 9U, 0U), 1U});
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 1U, 2U, 5U, 9U, 1U), 2U});
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 2U, 2U, 5U, 9U, 1U), 3U});
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 0U, 2U, 5U, 9U, 1U), 4U});
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 2U, 2U, 5U, 9U, 0U), 5U});
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 1U, 2U, 5U, 9U, 0U), 6U});
        cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 3U, 2U, 5U, 9U, 1U), 7U});
        cases.push_back({InstantiateInteriorKoThreatTemplate(owner, 3U, 4U, 10U, 5U, false), 0U});
        cases.push_back({InstantiateInteriorKoThreatTemplate(owner, 3U, 4U, 10U, 5U, true), 5U});
        // A2.1 compact edge (mode 5) across 4 edge orientations and compact corner templates across all D4 0..7
        for (const auto& [depth, width] : std::array<std::pair<uint8_t, uint8_t>, 2>{{{5U, 7U}, {6U, 7U}}}) {
            cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 0U, 2U, depth, width, 5U), 0U});
            cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 1U, 2U, depth, width, 5U), 6U});
            cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 2U, 2U, depth, width, 5U), 5U});
            cases.push_back({InstantiateEdgeKoThreatTemplate(owner, 3U, 2U, depth, width, 5U), 1U});
        }
        for (const auto& [h, w] : std::array<std::pair<uint8_t, uint8_t>, 4>{{{4U, 13U}, {5U, 10U}, {6U, 8U}, {7U, 7U}}}) {
            for (uint8_t cid = 0; cid < 4U; ++cid) {
                for (const bool transposed : {false, true}) {
                    cases.push_back({
                        InstantiateCornerKoThreatTemplate(owner, cid, h, w, transposed),
                        std::nullopt,
                    });
                }
            }
        }
    }

    for (const Case& c : cases) {
        ASSERT_TRUE(c.slot_res.has_value()) << c.slot_res.error().message;
        const KoThreatSlot& slot = *c.slot_res;
        const auto placed = InferKoThreatSlotPlacement(slot);
        ASSERT_TRUE(placed.has_value()) << slot.template_id;
        if (c.expected_orient.has_value()) {
            EXPECT_EQ(placed->orientation, *c.expected_orient) << slot.template_id;
        }
        EXPECT_EQ(placed->color_swapped, slot.owner == Color::kWhite);
        const auto recon = ReconstructKoThreatSlot(*placed);
        ASSERT_TRUE(recon.has_value()) << slot.template_id;
        EXPECT_EQ(recon->owner, slot.owner);
        EXPECT_EQ(recon->trigger_move, slot.trigger_move);
        EXPECT_EQ(recon->response_move, slot.response_move);
        EXPECT_EQ(recon->ignore_cashin_move, slot.ignore_cashin_move);
        EXPECT_EQ(SanitizeMask(recon->footprint), SanitizeMask(slot.footprint));
        EXPECT_EQ(SanitizeMask(recon->guard_zone), SanitizeMask(slot.guard_zone));
        EXPECT_EQ(
            SanitizeMask(recon->initial_black_stones), SanitizeMask(slot.initial_black_stones));
        EXPECT_EQ(
            SanitizeMask(recon->initial_white_stones), SanitizeMask(slot.initial_white_stones));
    }

    // 1b) P2 boundary validation: detached/misoriented corner and edge templates must be rejected by
    //     BOTH ReconstructKoThreatSlot and InferKoThreatSlotPlacement, while valid slides/interior pass.
    {
        EXPECT_FALSE(ReconstructKoThreatSlot({"corner_ko_6x8", Pt(1U, 1U), 0U, false}).has_value());
        EXPECT_FALSE(ReconstructKoThreatSlot({"corner_ko_6x8", Pt(0U, 1U), 0U, false}).has_value());
        EXPECT_FALSE(ReconstructKoThreatSlot({"corner_ko_6x8", Pt(0U, 10U), 4U, false}).has_value());
        EXPECT_FALSE(ReconstructKoThreatSlot({"corner_ko_6x8", Pt(12U, 11U), 2U, true}).has_value());

        EXPECT_FALSE(ReconstructKoThreatSlot({"edge_compact_5x7", Pt(1U, 1U), 0U, false}).has_value());
        EXPECT_FALSE(ReconstructKoThreatSlot({"edge_compact_5x7", Pt(3U, 1U), 5U, false}).has_value());
        EXPECT_FALSE(ReconstructKoThreatSlot({"edge_compact_5x7", Pt(13U, 0U), 0U, false}).has_value());
        EXPECT_FALSE(ReconstructKoThreatSlot({"edge_shallow_4x9", Pt(1U, 1U), 0U, false}).has_value());

        auto shift_slot_one = [](const KoThreatSlot& src) {
            KoThreatSlot out = src;
            out.trigger_move = Coord{static_cast<uint8_t>(src.trigger_move.row + 1U),
                                     static_cast<uint8_t>(src.trigger_move.col + 1U)};
            out.response_move = Coord{static_cast<uint8_t>(src.response_move.row + 1U),
                                      static_cast<uint8_t>(src.response_move.col + 1U)};
            out.ignore_cashin_move = Coord{static_cast<uint8_t>(src.ignore_cashin_move.row + 1U),
                                           static_cast<uint8_t>(src.ignore_cashin_move.col + 1U)};
            auto shift_mask = [](const BitMask361& m) {
                BitMask361 res;
                ForEachPoint(SanitizeMask(m), [&](uint16_t idx) {
                    const Coord c = MoveOrPass{idx}.to_coord();
                    res.set(Coord{static_cast<uint8_t>(c.row + 1U), static_cast<uint8_t>(c.col + 1U)});
                });
                return res;
            };
            out.footprint = shift_mask(src.footprint);
            out.guard_zone = OrthogonalNeighbors(out.footprint) & ~out.footprint;
            out.initial_black_stones = shift_mask(src.initial_black_stones);
            out.initial_white_stones = shift_mask(src.initial_white_stones);
            return out;
        };
        const auto valid_corner = InstantiateCornerKoThreatTemplate(Color::kBlack, 0U, 6U, 8U, false);
        const auto valid_edge = InstantiateEdgeKoThreatTemplate(Color::kWhite, 0U, 0U, 5U, 7U, 5U);
        ASSERT_TRUE(valid_corner.has_value());
        ASSERT_TRUE(valid_edge.has_value());
        EXPECT_FALSE(InferKoThreatSlotPlacement(shift_slot_one(*valid_corner)).has_value());
        EXPECT_FALSE(InferKoThreatSlotPlacement(shift_slot_one(*valid_edge)).has_value());

        // Positive controls: valid along-edge translations and edge-free interior template.
        EXPECT_TRUE(ReconstructKoThreatSlot({"edge_compact_5x7", Pt(0U, 5U), 0U, true}).has_value());
        EXPECT_TRUE(ReconstructKoThreatSlot({"edge_compact_5x7", Pt(3U, 0U), 5U, false}).has_value());
        EXPECT_TRUE(ReconstructKoThreatSlot({"edge_compact_5x7", Pt(13U, 4U), 6U, true}).has_value());
        EXPECT_TRUE(ReconstructKoThreatSlot({"interior_courtyard_10x5", Pt(3U, 4U), 0U, false}).has_value());
    }

    // 2) Digest sensitivity & query_id binding verification reject tampered history_path or max_visits_requested.
    TsumegoProblem p;
    p.to_play = Color::kBlack;
    p.polarity = ProblemPolarity::kLive;
    p.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    p.target_coord = Pt(0, 1);
    p.initial_board.black_stones.set(Pt(0, 0));
    p.initial_board.black_stones.set(Pt(0, 1));
    p.initial_board.white_stones.set(Pt(1, 0));
    p.initial_board.white_stones.set(Pt(1, 1));
    const auto ctx = AnalyzeProblemF1(p);
    ASSERT_TRUE(ctx.has_value());

    const std::vector<ColoredMove> real_path{
        ColoredMove{.color = Color::kBlack, .move = Mv(0, 2)},
    };
    const std::vector<ColoredMove> swapped_path{
        ColoredMove{.color = Color::kBlack, .move = Mv(0, 3)},
    };
    const std::string qid = "g1_t2_strict_c2_p1_s1_r1" + FormatQueryBindingSuffix(800U, real_path);

    SolveReport report;
    report.resolved_polarity = ProblemPolarity::kLive;
    report.best_status = LifeStatus::kUnconditionalAlive;
    report.evidence_level = EvidenceLevel::kEngineEstimated;
    report.stop_reason = StopReason::kSearchConverged;
    report.history_assumption = HistoryAssumption::kFreshSetup;
    report.budget_stats.tier2_queries = 1U;
    report.solution_sgf.board_size = kDefaultBoardSize;
    report.flywheel_record.problem_id = "tamper-001";
    report.flywheel_record.query_diagnostics = {
        QueryDiagnosticRecord{qid, "tier2", "strict", -2.5, 400U, 0U, "converged", false},
    };
    const auto digest_ok = ComputeSolveReportDigest(report);
    ASSERT_TRUE(digest_ok.has_value());

    SolveReport report_changed = report;
    report_changed.flywheel_record.tier2_branches.push_back(Tier2BranchRecord{
        .root_candidate = Mv(0, 2),
        .reached_plies = 1U,
        .branch_stop_reason = Tier2BranchStopReason::kSettled,
        .line = real_path,
    });
    const auto digest_changed = ComputeSolveReportDigest(report_changed);
    ASSERT_TRUE(digest_changed.has_value());
    EXPECT_NE(*digest_ok, *digest_changed);

    QueryExportMetadata valid_qm;
    valid_qm.diagnostic = report.flywheel_record.query_diagnostics[0];
    valid_qm.history_path = real_path;
    valid_qm.max_visits_requested = 800U;

    auto make_ctx = [&](const std::string& digest, const QueryExportMetadata& qm) {
        auto c = std::make_shared<SolverTrajectoryExportContext>();
        c->input_sha256 = *ComputeProblemInputSha256(p);
        c->manifest_sha256 = std::string(64U, 'a');
        c->bound_report_sha256 = digest;
        c->entered_move_selection = false;
        c->report_total_wall_ms = 0U;
        c->report_stop_reason = report.stop_reason;
        c->report_best_status = report.best_status;
        c->query_exports = {qm};
        return c;
    };

    auto export_with = [&](const TsumegoProblem& exp_prob,
                           const ResolvedProblemContext* exp_ctx,
                           const SolveReport& exp_report,
                           std::shared_ptr<const SolverTrajectoryExportContext> exp_ctx_ptr,
                           std::string explicit_input_sha = {}) {
        return SerializeTrajectoryRecordJson(TrajectoryExportInput{
            .problem = &exp_prob,
            .ctx = exp_ctx,
            .report = &exp_report,
            .export_context = std::move(exp_ctx_ptr),
            .problem_id = "tamper-001",
            .input_sha256 = std::move(explicit_input_sha),
            .manifest_sha256 = std::string(64U, 'a'),
        });
    };

    // Indivisibility: SolveWithExportResult cannot be aggregate-constructed or assembled by callers.
    static_assert(!std::is_aggregate_v<SolveWithExportResult>);
    static_assert(!std::is_constructible_v<
                  SolveWithExportResult,
                  SolveReport,
                  std::shared_ptr<const SolverTrajectoryExportContext>>);
    const SolveWithExportResult empty_bundle;
    EXPECT_FALSE(empty_bundle.has_export_context());
    EXPECT_FALSE(SerializeTrajectoryRecordJson(p, empty_bundle, "tamper-001", std::string(64U, 'a'))
                     .has_value());
    EXPECT_FALSE(
        SerializeTrajectoryRecordJson(p, *ctx, empty_bundle, "tamper-001", std::string(64U, 'a'))
            .has_value());

    const auto ok_ctx = make_ctx(*digest_ok, valid_qm);
    EXPECT_TRUE(export_with(p, &(*ctx), report, ok_ctx).has_value());
    EXPECT_TRUE(export_with(p, nullptr, report, ok_ctx).has_value());

    // Tampered history_path under identical query_id / elapsed_ms / wall_ms -> rejected
    QueryExportMetadata bad_hist = valid_qm;
    bad_hist.history_path = swapped_path;
    EXPECT_FALSE(export_with(p, &(*ctx), report, make_ctx(*digest_ok, bad_hist)).has_value());

    // Tampered max_visits_requested under identical query_id / elapsed_ms / wall_ms -> rejected
    QueryExportMetadata bad_visits = valid_qm;
    bad_visits.max_visits_requested = 1200U;
    EXPECT_FALSE(export_with(p, &(*ctx), report, make_ctx(*digest_ok, bad_visits)).has_value());

    // Mismatched report digest -> rejected
    EXPECT_FALSE(export_with(p, &(*ctx), report_changed, ok_ctx).has_value());

    // Foreign F1 ctx (different target_coord & polarity on same board) -> rejected even without override
    TsumegoProblem foreign_p = p;
    foreign_p.target_coord = Pt(1, 0);
    foreign_p.polarity = ProblemPolarity::kKill;
    const auto foreign_ctx = AnalyzeProblemF1(foreign_p);
    ASSERT_TRUE(foreign_ctx.has_value());
    EXPECT_FALSE(export_with(p, &(*foreign_ctx), report, ok_ctx).has_value());

    // Non-null ctx passed for an invalid problem whose AnalyzeProblemF1 fails -> rejected
    TsumegoProblem invalid_p = p;
    invalid_p.target_coord = Pt(10, 10); // empty point -> AnalyzeProblemF1 fails
    EXPECT_FALSE(AnalyzeProblemF1(invalid_p).has_value());
    EXPECT_FALSE(export_with(invalid_p, &(*ctx), report, ok_ctx).has_value());

    // Stale explicit input_sha256 when budget changes (24 -> 32) -> rejected
    TsumegoProblem budget_changed = p;
    budget_changed.budget.total_query_budget = 32U;
    EXPECT_FALSE(
        export_with(budget_changed, nullptr, report, nullptr, *ComputeProblemInputSha256(p))
            .has_value());

    // External metadata overrides alongside bound export_context -> rejected
    EXPECT_FALSE(SerializeTrajectoryRecordJson(TrajectoryExportInput{
                     .problem = &p,
                     .ctx = &(*ctx),
                     .report = &report,
                     .export_context = ok_ctx,
                     .problem_id = "tamper-001",
                     .manifest_sha256 = std::string(64U, 'a'),
                     .query_exports = {valid_qm},
                 })
                     .has_value());
    EXPECT_FALSE(SerializeTrajectoryRecordJson(TrajectoryExportInput{
                     .problem = &p,
                     .ctx = &(*ctx),
                     .report = &report,
                     .export_context = ok_ctx,
                     .problem_id = "tamper-001",
                     .manifest_sha256 = std::string(64U, 'a'),
                     .seki_check_reason = "override_attempt",
                 })
                     .has_value());

    // queue_ms tri-state serialization in low-level manual mode (std::nullopt -> null, 0 -> 0, 17 -> 17)
    {
        SolveReport q_rep = report;
        q_rep.budget_stats.tier2_queries = 3U;
        const std::string qid0 = "q0_t2_strict" + FormatQueryBindingSuffix(800U, real_path);
        const std::string qid1 = "q1_t2_strict" + FormatQueryBindingSuffix(800U, real_path);
        const std::string qid2 = "q2_t2_strict" + FormatQueryBindingSuffix(800U, real_path);
        q_rep.flywheel_record.query_diagnostics = {
            QueryDiagnosticRecord{qid0, "tier2", "strict", -2.5, 400U, 0U, "converged", false},
            QueryDiagnosticRecord{qid1, "tier2", "strict", -2.5, 400U, 0U, "converged", false},
            QueryDiagnosticRecord{qid2, "tier2", "strict", -2.5, 400U, 0U, "converged", false},
        };
        QueryExportMetadata qe0 = valid_qm;
        qe0.diagnostic = q_rep.flywheel_record.query_diagnostics[0];
        EXPECT_FALSE(qe0.queue_ms.has_value()); // default std::nullopt!
        QueryExportMetadata qe1 = qe0;
        qe1.diagnostic = q_rep.flywheel_record.query_diagnostics[1];
        qe1.queue_ms = 0U;
        QueryExportMetadata qe2 = qe0;
        qe2.diagnostic = q_rep.flywheel_record.query_diagnostics[2];
        qe2.queue_ms = 17U;

        const auto q_json = SerializeTrajectoryRecordJson(TrajectoryExportInput{
            .problem = &p,
            .ctx = &(*ctx),
            .report = &q_rep,
            .problem_id = "queue-001",
            .manifest_sha256 = std::string(64U, 'a'),
            .query_exports = {qe0, qe1, qe2},
        });
        ASSERT_TRUE(q_json.has_value()) << q_json.error().reason;
        const auto diag = nlohmann::json::parse(*q_json).at("query_diagnostics");
        ASSERT_EQ(diag.size(), 3U);
        EXPECT_TRUE(diag[0].at("queue_ms").is_null());
        EXPECT_EQ(diag[1].at("queue_ms"), 0U);
        EXPECT_EQ(diag[2].at("queue_ms"), 17U);
    }

    // Out-of-bounds QueryBudgetConfig rejected cleanly at SerializeTrajectoryRecordJson (never silently clamped),
    // while frozen schema boundary limits succeed.
    {
        auto expect_budget_rejected = [&](auto mutate) {
            TsumegoProblem bad_p = p;
            mutate(bad_p.budget);
            const auto bad_res = SerializeTrajectoryRecordJson(TrajectoryExportInput{
                .problem = &bad_p,
                .report = &report,
                .problem_id = "budget-oob-001",
                .manifest_sha256 = std::string(64U, 'a'),
            });
            EXPECT_FALSE(bad_res.has_value());
            if (!bad_res.has_value()) {
                EXPECT_EQ(bad_res.error().field, "effective_budget");
            }
        };
        expect_budget_rejected([](QueryBudgetConfig& b) { b.total_query_budget = 0U; });
        expect_budget_rejected([](QueryBudgetConfig& b) { b.total_query_budget = 65U; });
        expect_budget_rejected([](QueryBudgetConfig& b) { b.max_focus_queries = 65U; });
        expect_budget_rejected([](QueryBudgetConfig& b) { b.max_tier2_queries = 65U; });
        expect_budget_rejected([](QueryBudgetConfig& b) { b.max_fallback_queries = 65U; });
        expect_budget_rejected([](QueryBudgetConfig& b) { b.min_candidate_visits = 0U; });
        expect_budget_rejected([](QueryBudgetConfig& b) { b.min_candidate_visits = 100001U; });
        expect_budget_rejected([](QueryBudgetConfig& b) { b.tier2_max_plies = 257U; });
        expect_budget_rejected([](QueryBudgetConfig& b) { b.timeout_ms = 0U; });
        expect_budget_rejected([](QueryBudgetConfig& b) { b.timeout_ms = 3600001U; });

        TsumegoProblem bound_p = p;
        bound_p.budget.total_query_budget = 64U;
        bound_p.budget.tier2_max_plies = 256U;
        SolveReport bound_rep = report;
        const std::string qid_b = "qb_t2_strict" + FormatQueryBindingSuffix(800U, real_path);
        bound_rep.flywheel_record.query_diagnostics = {
            QueryDiagnosticRecord{qid_b, "tier2", "strict", -2.5, 400U, 0U, "converged", false},
        };
        QueryExportMetadata qm_b = valid_qm;
        qm_b.diagnostic = bound_rep.flywheel_record.query_diagnostics[0];
        EXPECT_TRUE(SerializeTrajectoryRecordJson(TrajectoryExportInput{
                        .problem = &bound_p,
                        .report = &bound_rep,
                        .problem_id = "budget-bound-001",
                        .manifest_sha256 = std::string(64U, 'a'),
                        .query_exports = {qm_b},
                    })
                        .has_value());

        // Template set version defaults to v2-compact across framing & trajectory export while
        // preserving explicit historical version labels.
        EXPECT_EQ(FramingConfig{}.ko_threat_template_set_version, "v2-compact");
        QueryExportMetadata qm_default_ver = qm_b;
        qm_default_ver.has_reference_state = true;
        qm_default_ver.sente_dame_coord = Pt(10U, 10U);
        qm_default_ver.template_set_version.clear();
        const auto json_default_ver = SerializeTrajectoryRecordJson(TrajectoryExportInput{
            .problem = &bound_p,
            .report = &bound_rep,
            .problem_id = "tpl-ver-default",
            .manifest_sha256 = std::string(64U, 'a'),
            .query_exports = {qm_default_ver},
        });
        ASSERT_TRUE(json_default_ver.has_value()) << json_default_ver.error().reason;
        EXPECT_EQ(
            nlohmann::json::parse(*json_default_ver).at("query_diagnostics")[0]
                .at("reference_state").at("template_set_version").get<std::string>(),
            "v2-compact");

        QueryExportMetadata qm_hist_ver = qm_default_ver;
        qm_hist_ver.template_set_version = "v1-mvp";
        const auto json_hist_ver = SerializeTrajectoryRecordJson(TrajectoryExportInput{
            .problem = &bound_p,
            .report = &bound_rep,
            .problem_id = "tpl-ver-hist",
            .manifest_sha256 = std::string(64U, 'a'),
            .query_exports = {qm_hist_ver},
        });
        ASSERT_TRUE(json_hist_ver.has_value()) << json_hist_ver.error().reason;
        EXPECT_EQ(
            nlohmann::json::parse(*json_hist_ver).at("query_diagnostics")[0]
                .at("reference_state").at("template_set_version").get<std::string>(),
            "v1-mvp");
    }
}

} // namespace
} // namespace tsumego::v1
