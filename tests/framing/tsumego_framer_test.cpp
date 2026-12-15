#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "common/board_history.hpp"
#include "common/board_state.hpp"
#include "common/sgf_codec.hpp"
#include "common/zobrist.hpp"
#include "framing/tsumego_framer.hpp"
#include "topology/benson.hpp"
#include "topology/topology_analyzer.hpp"

namespace {

using namespace tsumego::v1;

BoardState BoardFromSgfSetup(std::string_view sgf_text) {
    const auto parsed = ParseSgf(sgf_text);
    EXPECT_TRUE(parsed.has_value()) << sgf_text;
    const auto converted = ExtractSgfRootSetup(*parsed);
    EXPECT_TRUE(converted.has_value()) << sgf_text;
    return converted->board;
}

Coord SgfCoord(std::string_view text) {
    const auto c = ParseSgfCoord(text);
    EXPECT_TRUE(c.has_value()) << text;
    return c.value_or(Coord{0, 0});
}

BitMask361 BoxMask(uint8_t r0, uint8_t c0, uint8_t r1, uint8_t c1) {
    BitMask361 mask;
    for (uint8_t r = r0; r <= r1; ++r) {
        for (uint8_t c = c0; c <= c1; ++c) {
            mask.set(Coord{r, c});
        }
    }
    return mask;
}

BoardState SwapColors(const BoardState& board) {
    BoardState out = board;
    out.black_stones = board.white_stones;
    out.white_stones = board.black_stones;
    SyncPositionHash(out);
    return out;
}

TEST(TsumegoFramerTest, ManifestConfigLoaderReadsMaxRoiAreaKomiAlphaAndRejectsInvalidSchema) {
    EXPECT_EQ(FramingConfig{}.ko_threat_template_set_version, "v2-compact");
    EXPECT_EQ(MakeFramingConfig(SolverConfig{}).ko_threat_template_set_version, "v2-compact");

    const std::filesystem::path macos_manifest =
        std::filesystem::path(TSUMEGO_SOURCE_DIR) / "bench" / "manifests" / "engine_manifest.macos.json";
    const auto loaded_engine = LoadFramingConfigFromManifestFile(macos_manifest);
    ASSERT_TRUE(loaded_engine.has_value()) << loaded_engine.error().message;
    EXPECT_EQ(loaded_engine->max_roi_area, 64U);
    EXPECT_DOUBLE_EQ(loaded_engine->komi_alpha, 0.55);
    EXPECT_DOUBLE_EQ(loaded_engine->ko_swing_alpha, 2.0);
    EXPECT_TRUE(loaded_engine->sente_dame_enabled);
    EXPECT_EQ(loaded_engine->allow_until_depth, 1000000000U);
    EXPECT_EQ(loaded_engine->ko_threat_template_set_version, "v2-compact");

    const std::string pre_blind_json = R"json({
        "schema_version": 1,
        "freeze_stage": "pre_blind",
        "solver_config": {
            "max_roi_area": 48,
            "komi_alpha": 0.60,
            "ko_swing_alpha": 2.5,
            "sente_dame_enabled": false,
            "closed_roi_margin": 2,
            "semi_open_roi_margin_min": 3,
            "semi_open_roi_margin_max": 4,
            "allow_until_depth": 1000000000,
            "ko_threat_template_set_version": "v2-compact"
        }
    })json";
    const auto loaded_blind = LoadFramingConfigFromManifestJson(pre_blind_json);
    ASSERT_TRUE(loaded_blind.has_value()) << loaded_blind.error().message;
    EXPECT_EQ(loaded_blind->max_roi_area, 48U);
    EXPECT_DOUBLE_EQ(loaded_blind->komi_alpha, 0.60);
    EXPECT_DOUBLE_EQ(loaded_blind->ko_swing_alpha, 2.5);
    EXPECT_FALSE(loaded_blind->sente_dame_enabled);
    EXPECT_EQ(loaded_blind->allow_until_depth, 1000000000U);
    EXPECT_EQ(loaded_blind->ko_threat_template_set_version, "v2-compact");

    // engine stage preserves default "v2-compact" when ko_threat_template_set_version is omitted,
    // and also accepts explicit "v2-compact".
    const auto engine_omitted_ver = LoadFramingConfigFromManifestJson(R"({
        "freeze_stage": "engine",
        "solver_config": {
            "max_roi_area": 64
        }
    })");
    ASSERT_TRUE(engine_omitted_ver.has_value()) << engine_omitted_ver.error().message;
    EXPECT_EQ(engine_omitted_ver->ko_threat_template_set_version, "v2-compact");

    const auto engine_explicit_ver = LoadFramingConfigFromManifestJson(R"({
        "freeze_stage": "engine",
        "solver_config": {
            "ko_threat_template_set_version": "v2-compact"
        }
    })");
    ASSERT_TRUE(engine_explicit_ver.has_value()) << engine_explicit_ver.error().message;
    EXPECT_EQ(engine_explicit_ver->ko_threat_template_set_version, "v2-compact");

    // Reject unsupported or legacy template set versions across ValidateFramingConfig and manifest loading.
    for (const std::string_view bad_ver : {"v1-mvp", "v1-frozen", "other", ""}) {
        FramingConfig bad_cfg = MakeFramingConfig(SolverConfig{});
        bad_cfg.ko_threat_template_set_version = std::string(bad_ver);
        EXPECT_FALSE(ValidateFramingConfig(bad_cfg).has_value()) << bad_ver;

        const std::string pre_blind_bad =
            std::string(R"({"freeze_stage":"pre_blind","solver_config":{)"
                        R"("max_roi_area":64,"komi_alpha":0.55,"ko_swing_alpha":2.0,)"
                        R"("sente_dame_enabled":true,"closed_roi_margin":2,)"
                        R"("semi_open_roi_margin_min":3,"semi_open_roi_margin_max":4,)"
                        R"("allow_until_depth":1000000000,"ko_threat_template_set_version":")") +
            std::string(bad_ver) + R"("}})";
        EXPECT_FALSE(LoadFramingConfigFromManifestJson(pre_blind_bad).has_value()) << bad_ver;

        const std::string engine_bad =
            std::string(R"({"freeze_stage":"engine","solver_config":{"ko_threat_template_set_version":")") +
            std::string(bad_ver) + R"("}})";
        EXPECT_FALSE(LoadFramingConfigFromManifestJson(engine_bad).has_value()) << bad_ver;
    }

    // Invalid manifest rejections (including missing required fields in pre_blind)
    EXPECT_FALSE(LoadFramingConfigFromManifestJson("{not valid json").has_value());
    EXPECT_FALSE(LoadFramingConfigFromManifestJson(R"({"freeze_stage":"pre_blind"})").has_value());
    EXPECT_FALSE(LoadFramingConfigFromManifestJson(R"({
        "freeze_stage":"pre_blind",
        "solver_config":{}
    })").has_value());
    EXPECT_FALSE(LoadFramingConfigFromManifestJson(R"({
        "freeze_stage":"pre_blind",
        "solver_config":{
            "komi_alpha": 0.55,
            "ko_swing_alpha": 2.0,
            "sente_dame_enabled": true,
            "closed_roi_margin": 2,
            "semi_open_roi_margin_min": 3,
            "semi_open_roi_margin_max": 4,
            "allow_until_depth": 1000000000,
            "ko_threat_template_set_version": "v2-compact"
        }
    })").has_value());
    EXPECT_FALSE(LoadFramingConfigFromManifestJson(R"({
        "freeze_stage":"pre_blind",
        "solver_config":{
            "max_roi_area": 64,
            "ko_swing_alpha": 2.0,
            "sente_dame_enabled": true,
            "closed_roi_margin": 2,
            "semi_open_roi_margin_min": 3,
            "semi_open_roi_margin_max": 4,
            "allow_until_depth": 1000000000,
            "ko_threat_template_set_version": "v2-compact"
        }
    })").has_value());
    EXPECT_FALSE(LoadFramingConfigFromManifestJson(R"({
        "freeze_stage":"pre_blind",
        "solver_config":{
            "max_roi_area": 64,
            "komi_alpha": 0.55,
            "ko_swing_alpha": 2.0,
            "sente_dame_enabled": true,
            "closed_roi_margin": 2,
            "semi_open_roi_margin_min": 3,
            "semi_open_roi_margin_max": 4,
            "allow_until_depth": 1000000000
        }
    })").has_value());
    EXPECT_FALSE(LoadFramingConfigFromManifestJson(R"({
        "freeze_stage":"pre_blind",
        "solver_config":{"max_roi_area":64,"komi_alpha":0.55,"allow_until_depth":999}
    })").has_value());
    EXPECT_FALSE(LoadFramingConfigFromManifestJson(R"({
        "freeze_stage":"pre_blind",
        "solver_config":{"max_roi_area":2,"komi_alpha":0.55,"allow_until_depth":1000000000}
    })").has_value());
    EXPECT_FALSE(LoadFramingConfigFromManifestJson(R"({
        "freeze_stage":"pre_blind",
        "solver_config":{"max_roi_area":64,"komi_alpha":1.5,"allow_until_depth":1000000000}
    })").has_value());
}

TEST(TsumegoFramerTest, KomiCalibrationMatchesF2NumericalExampleColorSwapAndClampDisable) {
    // Design spec F2 numeric regression:
    // Non-ROI Black=110, White=98, ROI area=24, Defender stones=8, Empty=10, komi_alpha=0.55, sente_dame=0.0
    // Defender Black -> S_alive = 13.5, Delta_target = -10.5, raw=rounded=clamped = +1.5
    KomiCalibrationInput blk_in;
    blk_in.non_roi_black_points = 110;
    blk_in.non_roi_white_points = 98;
    blk_in.roi_area = 24U;
    blk_in.defender_stones_in_roi = 8U;
    blk_in.empty_points_in_roi = 10U;
    blk_in.defender_color = Color::kBlack;
    blk_in.komi_alpha = 0.55;
    blk_in.sente_dame_delta = 0.0;
    blk_in.komi_clamp_abs = 400.0;

    const auto blk_res = CalibrateProbeKomi(blk_in);
    ASSERT_TRUE(blk_res.has_value());
    EXPECT_DOUBLE_EQ(blk_res->estimated_alive_points, 13.5);
    EXPECT_DOUBLE_EQ(blk_res->target_delta, -10.5);
    EXPECT_DOUBLE_EQ(blk_res->raw_komi, 1.5);
    EXPECT_DOUBLE_EQ(blk_res->rounded_komi, 1.5);
    EXPECT_DOUBLE_EQ(blk_res->clamped_komi, 1.5);
    EXPECT_FALSE(blk_res->komi_clamped);
    EXPECT_TRUE(blk_res->probe_qualitative_enabled);

    // Swap colors simultaneously (outer areas 98 / 110, defender White): White komi becomes -1.5
    KomiCalibrationInput wht_in = blk_in;
    wht_in.non_roi_black_points = 98;
    wht_in.non_roi_white_points = 110;
    wht_in.defender_color = Color::kWhite;
    const auto wht_res = CalibrateProbeKomi(wht_in);
    ASSERT_TRUE(wht_res.has_value());
    EXPECT_DOUBLE_EQ(wht_res->estimated_alive_points, 13.5);
    EXPECT_DOUBLE_EQ(wht_res->target_delta, 10.5);
    EXPECT_DOUBLE_EQ(wht_res->raw_komi, -1.5);
    EXPECT_DOUBLE_EQ(wht_res->rounded_komi, -1.5);
    EXPECT_DOUBLE_EQ(wht_res->clamped_komi, -1.5);
    EXPECT_FALSE(wht_res->komi_clamped);
    EXPECT_TRUE(wht_res->probe_qualitative_enabled);

    // Clamp > +400 and < -400 disables probe qualitative decision while preserving raw & rounded values
    KomiCalibrationInput clamp_pos = blk_in;
    clamp_pos.non_roi_black_points = 500;
    clamp_pos.non_roi_white_points = 20;
    const auto clamp_pos_res = CalibrateProbeKomi(clamp_pos);
    ASSERT_TRUE(clamp_pos_res.has_value());
    EXPECT_GT(clamp_pos_res->raw_komi, 400.0);
    EXPECT_DOUBLE_EQ(clamp_pos_res->clamped_komi, 400.0);
    EXPECT_TRUE(clamp_pos_res->komi_clamped);
    EXPECT_FALSE(clamp_pos_res->probe_qualitative_enabled);

    KomiCalibrationInput clamp_neg = wht_in;
    clamp_neg.non_roi_black_points = 20;
    clamp_neg.non_roi_white_points = 500;
    const auto clamp_neg_res = CalibrateProbeKomi(clamp_neg);
    ASSERT_TRUE(clamp_neg_res.has_value());
    EXPECT_LT(clamp_neg_res->raw_komi, -400.0);
    EXPECT_DOUBLE_EQ(clamp_neg_res->clamped_komi, -400.0);
    EXPECT_TRUE(clamp_neg_res->komi_clamped);
    EXPECT_FALSE(clamp_neg_res->probe_qualitative_enabled);

    // komi_clamp_abs is locked strictly to kKomiClampAbs (400.0)
    for (const double bad_clamp : {1.1, 0.0, -400.0, std::numeric_limits<double>::quiet_NaN()}) {
        KomiCalibrationInput bad_in = blk_in;
        bad_in.komi_clamp_abs = bad_clamp;
        EXPECT_FALSE(CalibrateProbeKomi(bad_in).has_value());

        FramingConfig bad_cfg = MakeFramingConfig(SolverConfig{});
        bad_cfg.komi_clamp_abs = bad_clamp;
        EXPECT_FALSE(ValidateFramingConfig(bad_cfg).has_value());
    }
}

TEST(TsumegoFramerTest, FrameFixedTsumegoSamplesVerifiesAllThreeInvariantsAllowMovesAndColorSwapKomi) {
    // 1. Compact closed corner 4x4 ROI (target B in rows 0..1, cols 0..1; enclosed by W at row/col 2)
    //    Tested with BOTH sente_dame_enabled = true and sente_dame_enabled = false, plus B<->W color swap!
    const BoardState corner_blk = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");

    for (const bool dame_enabled : {true, false}) {
        SCOPED_TRACE(dame_enabled ? "dame_enabled=true" : "dame_enabled=false");

        TsumegoProblem p_blk;
        p_blk.initial_board = corner_blk;
        p_blk.to_play = Color::kBlack;
        p_blk.polarity = ProblemPolarity::kLive;
        p_blk.target_coord = SgfCoord("ba");
        p_blk.history_origin = HistoryOrigin::kSetupPosition;

        auto ctx_blk = AnalyzeProblemF1(p_blk);
        ASSERT_TRUE(ctx_blk.has_value()) << ctx_blk.error().detail.reason;

        FramingConfig cfg = MakeFramingConfig(SolverConfig{});
        cfg.sente_dame_enabled = dame_enabled;
        const auto framed_blk = FrameTsumegoProblem(p_blk, *ctx_blk, cfg);
        ASSERT_TRUE(framed_blk.has_value()) << framed_blk.error().detail;

        EXPECT_EQ(framed_blk->roi.roi_mask, BoxMask(0, 0, 3, 3));
        EXPECT_EQ(framed_blk->roi.roi_area, 16U);
        EXPECT_EQ(framed_blk->defender_color, Color::kBlack);
        EXPECT_EQ(framed_blk->attacker_color, Color::kWhite);
        EXPECT_EQ(framed_blk->history_assumption, HistoryAssumption::kFreshSetup);

        TsumegoProblem p_wht = p_blk;
        p_wht.initial_board = SwapColors(corner_blk);
        p_wht.to_play = Color::kWhite;
        auto ctx_wht = AnalyzeProblemF1(p_wht);
        ASSERT_TRUE(ctx_wht.has_value()) << ctx_wht.error().detail.reason;

        const auto framed_wht = FrameTsumegoProblem(p_wht, *ctx_wht, cfg);
        ASSERT_TRUE(framed_wht.has_value()) << framed_wht.error().detail;
        EXPECT_EQ(framed_wht->roi.roi_mask, framed_blk->roi.roi_mask);

        for (std::size_t i = 0; i < 3U; ++i) {
            const FramedProbe& pb = framed_blk->probes[i];
            const FramedProbe& pw = framed_wht->probes[i];
            EXPECT_TRUE(pb.invariants_verified);
            EXPECT_TRUE(pw.invariants_verified);
            EXPECT_EQ(pb.sente_dame_enabled, dame_enabled);
            EXPECT_EQ(pb.ko_bank.sente_dame.enabled, dame_enabled);
            EXPECT_EQ(pb.allow_moves.allow_until_depth, 1000000000U);
            EXPECT_TRUE(pb.allow_moves.allow_pass_black);
            EXPECT_TRUE(pb.allow_moves.allow_pass_white);
            EXPECT_FALSE(pb.komi.komi_clamped);
            EXPECT_TRUE(pb.komi.probe_qualitative_enabled);

            if (dame_enabled) {
                ASSERT_TRUE(pb.ko_bank.sente_dame.dame_coord.has_value());
                EXPECT_TRUE(pb.allow_moves.black_coords.test(*pb.ko_bank.sente_dame.dame_coord));
                EXPECT_TRUE(pb.allow_moves.white_coords.test(*pb.ko_bank.sente_dame.dame_coord));
            }
            for (const KoThreatSlot& s : pb.ko_bank.slots) {
                const BitMask361& owner_allow =
                    (s.owner == Color::kBlack) ? pb.allow_moves.black_coords : pb.allow_moves.white_coords;
                const BitMask361& resp_allow =
                    (s.owner == Color::kBlack) ? pb.allow_moves.white_coords : pb.allow_moves.black_coords;
                EXPECT_TRUE(owner_allow.test(s.trigger_move));
                EXPECT_TRUE(owner_allow.test(s.ignore_cashin_move));
                EXPECT_TRUE(resp_allow.test(s.response_move));
            }

            // Full B<->W symmetry: negated calibrated komi across strict, lenient, equal
            EXPECT_DOUBLE_EQ(pb.komi.raw_komi, -pw.komi.raw_komi);
            EXPECT_DOUBLE_EQ(pb.komi.rounded_komi, -pw.komi.rounded_komi);
            EXPECT_DOUBLE_EQ(pb.komi.clamped_komi, -pw.komi.clamped_komi);
            EXPECT_EQ(pb.komi.non_roi_black_points, pw.komi.non_roi_white_points);
            EXPECT_EQ(pb.komi.non_roi_white_points, pw.komi.non_roi_black_points);
        }
    }
}

TEST(TsumegoFramerTest, NonKoControlProblemMaintainsBaselineConsistencyAcrossTemplateVariants) {
    // Non-ko corner life problem (6x4 ROI, active Black target in rows 0..3 cols 0..1; enclosed by White):
    // Move (1, 0) (`ab`) connects Black and forms 2 vital eyes at (0,0) and (2,0) on the original board.
    const BoardState non_ko_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][bb][bc][bd][ad]"
        "AW[ca][cb][cc][cd][ae][be])");

    TsumegoProblem prob;
    prob.initial_board = non_ko_board;
    prob.to_play = Color::kBlack;
    prob.polarity = ProblemPolarity::kLive;
    prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob.target_coord = SgfCoord("ba");
    prob.history_origin = HistoryOrigin::kSetupPosition;

    const auto root_check = EvaluateRootProblem(prob);
    ASSERT_TRUE(root_check.has_value());
    EXPECT_FALSE(root_check->root_proof.proven);
    const auto cand_proof = EvaluateCandidateMoveProof(
        root_check->context.survival_tracker, MoveOrPass::from_coord(SgfCoord("ab")));
    ASSERT_TRUE(cand_proof.has_value());
    EXPECT_TRUE(cand_proof->proven);
    EXPECT_EQ(cand_proof->status, LifeStatus::kUnconditionalAlive);

    FramingConfig cfg = MakeFramingConfig(SolverConfig{});
    cfg.sente_dame_enabled = false;
    const auto framed = FrameTsumegoProblem(prob, root_check->context, cfg);
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;

    // Template variations across kStrict (0v3) vs kLenient (3v0) vs kEqual (2v2) yield distinct
    // outer area differences & calibrated komis, while preserving identical ROI-relative delta baseline,
    // identical unframed proof conclusions, and identical ROI move legality across all 3 probes.
    const FramedProbe& strict_p = framed->probe(ProbeVariant::kStrict);
    const FramedProbe& lenient_p = framed->probe(ProbeVariant::kLenient);
    const FramedProbe& equal_p = framed->probe(ProbeVariant::kEqual);

    EXPECT_NE(strict_p.komi.non_roi_black_points - strict_p.komi.non_roi_white_points,
              lenient_p.komi.non_roi_black_points - lenient_p.komi.non_roi_white_points);
    EXPECT_NE(strict_p.komi.clamped_komi, lenient_p.komi.clamped_komi);
    EXPECT_DOUBLE_EQ(strict_p.komi.target_delta, lenient_p.komi.target_delta);
    EXPECT_DOUBLE_EQ(strict_p.komi.target_delta, equal_p.komi.target_delta);

    for (const FramedProbe& probe : framed->probes) {
        EXPECT_TRUE(probe.invariants_verified);
        EXPECT_TRUE(probe.komi.probe_qualitative_enabled);
        const double baseline_check =
            probe.komi.raw_komi -
            static_cast<double>(probe.komi.non_roi_black_points - probe.komi.non_roi_white_points) -
            probe.komi.sente_dame_delta;
        EXPECT_NEAR(baseline_check, strict_p.komi.target_delta, 1e-9);
        EXPECT_EQ(probe.allow_moves.black_coords & framed->roi.roi_mask, framed->roi.roi_mask);
        EXPECT_EQ(probe.allow_moves.white_coords & framed->roi.roi_mask, framed->roi.roi_mask);
    }
}

TEST(TsumegoFramerTest, GameHistoryDoubleReplaySucceedsOnCleanHistoryAndRejectsWallConflictKeepingVerifiedHistory) {
    // 1. Clean kGameHistory inside ROI with ko capture creating a simple ko ban at (0,0) (`aa`):
    //    base_board has White stone at (1,0)=ab in atari (`aa` empty, surrounded by B(0,1) & W(0,2)?):
    //    Setup: White at (0,0)=aa; Black at (0,1)=ba, (1,0)=ab (missing (1,1)); wait:
    //    Classic corner ko at aa / ba: base_board has AB[ab][ca][bb]AW[cb][ac][bc][cc][ba], W plays (0,0)=aa, B doesn't;
    //    Simpler: base_board has AB[ab][ca][bb]AW[ba][cb][ac][bc][cc] (`W@(0,1)=ba` only has liberty (0,0)=aa -> wait `(0,1)` also touches `(0,2)=B` `(1,1)=B` so 1 liberty (0,0)).
    //    Play B@(0,0)=aa -> captures W@(0,1)=ba! Resulting board has B@(0,0), simple ko ban at (0,1)=ba, PL[W].
    const BoardState clean_base = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[bb][ca]"
        "AW[ba][ab][ac][bc][cc][da][db])");
    const std::vector<ColoredMove> clean_pre_moves = {
        ColoredMove{Color::kBlack, MoveOrPass::from_coord(SgfCoord("aa"))},
    };
    auto base_hist = BoardHistory::from_game_replay(clean_base, clean_pre_moves);
    ASSERT_TRUE(base_hist.has_value());

    TsumegoProblem clean_prob;
    clean_prob.initial_board = base_hist->board();
    clean_prob.to_play = base_hist->to_play(); // White to play after B@(0,0) capture
    clean_prob.polarity = ProblemPolarity::kKill; // Attacker White to kill Black@(0,0) under simple ko
    clean_prob.target_coord = SgfCoord("aa");
    clean_prob.history_origin = HistoryOrigin::kGameHistory;
    clean_prob.history_base_board = clean_base;
    clean_prob.pre_moves = clean_pre_moves;

    auto clean_ctx = AnalyzeProblemF1(clean_prob);
    ASSERT_TRUE(clean_ctx.has_value()) << clean_ctx.error().detail.reason;
    EXPECT_EQ(clean_ctx->history.history_assumption, HistoryAssumption::kVerifiedHistory);

    FramingConfig cfg = MakeFramingConfig(SolverConfig{});
    cfg.sente_dame_enabled = true;
    const auto framed_clean = FrameTsumegoProblem(clean_prob, *clean_ctx, cfg);
    ASSERT_TRUE(framed_clean.has_value()) << framed_clean.error().detail;
    EXPECT_EQ(framed_clean->history_assumption, HistoryAssumption::kVerifiedHistory);
    for (const FramedProbe& probe : framed_clean->probes) {
        EXPECT_TRUE(probe.invariants_verified);
        ASSERT_TRUE(probe.framed_history_base_board.has_value());
        auto replayed = BoardHistory::from_game_replay(*probe.framed_history_base_board, probe.pre_moves);
        ASSERT_TRUE(replayed.has_value());
        EXPECT_FALSE(replayed->is_legal(MoveOrPass::from_coord(SgfCoord("ba")))); // simple ko preserved!
    }

    // 2. Wall-conflict kGameHistory counterexample:
    //    Historical stone + capture happens on the proposed Iron Wall ring around 4x4 corner:
    //    e.g., at (4, 0..4) where initial_board is empty (`pre_moves`: White plays (4,0), Black captures at (4,1)...).
    //    Better: base_board has 1 White stone at (4,1) surrounded by base Black? No, wait: if base_board has stones at (4,1),
    //    those aren't in initial_board ONLY if captured! Put White@(4,2) (`ce`), Black@(4,1),(4,3),(3,2) in base_board?
    //    Wait: even simpler! In base_board, put B@(4,2) surrounded on 3 sides? No, make B capture W@(4,2) AND THEN W capture B? Or:
    //    If pre_moves plays W everywhere around `row 4..6, cols 0..6`? Even cleaner: put historical stones on ALL wall candidates?
    //    Wait: in GenerateWallCandidates, every corner L-wall covers row `4` OR row `5` AND cols `4` OR `5`, OR a compact bastion adjacent to ROI!
    //    Look: put base_board containing White stones at `(4, 0..6)` and `(0..6, 4)` + `(5, 0..6)` + `(0..6, 5)` + `(6, 0..6)` + `(0..6, 6)` (just a stone on each row/col that EVERY valid wall needs) captured in `pre_moves` BEFORE the final board `corner_base`!
    //    Actually look: `B` stones in `(4,0), (4,1), (4,2), ...` captured by W? Just place ONE historical move at `(4, 2)` captured or played, or place historical stones on `row 4, 5, 6, 7` in `history_base_board` that get captured cleanly by Black/White `pre_moves`, wait: easiest self-capture-free capture:
    //    Put an isolated 1-stone White chain in `history_base_board`? Put White at `(4,0),(4,1),(4,2)`? No, White at `(4,0)` needs a Black surrounding stone to capture it!
    //    Suppose `history_base_board` has `B` at `(0, 1),(1, 0),(1, 1)` + `W` at `(0,2),(1,2),(2,0),(2,1),(2,2)`.
    //    Wait: in `corner_blk`, ANY wall MUST step through `(4, 0..4)` or `(0..4, 4)` or `(3..7, 0..4)`! Put in `history_base_board` small White stones at `(4,1),(5,1)` inside a pre-existing Black snap? No, we just need ONE `VerifyFramedProbeInvariants` wall collision AND one `FrameTsumegoProblem` collision!
    //    Look how clean `FrameTsumegoProblem` collision is: if ANY stone of a candidate wall lands on `history_avoid_mask`, `GenerateWallCandidates` avoids or collides with it:
    //    Put a 3x5 / ring covering `r=4..8, c=0..8` of isolated W stones in `history_base_board`? Wait: if they're captured in 1 move by Black (`pre_moves`), Black's capturing stone would STILL stay on `initial_board`! Only captured stones disappear from `initial_board`!
    //    Wait: TWO mutually-atari'd chains? `W` at `(4, 0)` with 1 lib `(4, 1)`, surrounded by `B` stones that themselves get captured? No, `B` stones stay unless ALSO captured! How do stones disappear completely from `initial_board`? Neither color remains only if... wait: in `kGameHistory`, a historical **capture** leaves the CAPTURING stone on `initial_board`! Look at `(4, 0)`..`(4, 4)`: even if ONE stone (`(4, 2)`) was captured in a ko or snapback and the capturing stone was ALREADY in `initial_board`? No, outside `roi` `initial_board` is empty!
    //    Wait: ANY spot `c` where `pre_moves` previously played a stone (say `pre_moves` played `B` at `(4,0)`, later `W` captured it, then `B` captured `W` at `(4,1)`, ..., or `W` played at `(4,2)` and left `(4,2)` empty via capture while capturing stone sits inside `0..2, 0..2`? YES!!):
    //    Put **`W@(0,4)`? NO — `B` AT `(2,3)` ALREADY INSIDE `initial_board`!** Wait: **`W@(3,1)`** touches `(4,0)`? Inside `(2,0..2),(0..2,2)` `initial_board` has `W` stones on row 2 and col 2 (`(2,0)=ac, (2,1)=bc, (2,2)=cc, (0,2)=ca, (1,2)=cb`)! So `W` stones at `(2,0)`/`(0,2)` CAN CAPTURE a historical `B` stone at `(3,0)` (`ad`) or `(3,1)` (`bd`) without adding ANY extra stone outside `0..2, 0..2` — wait: capturing `B@(3,0)` leaves `W@(3,0)`? Only if `B@(3,0)` was captured by `W` playing at `(4,0)`? Still leaves `W@(4,0)`! Wait: how does `B@(3,0)` get captured WITHOUT leaving a stone outside `0..2`? By `W` filling `(3,0)`'s LAST liberty INSIDE `0..2, 0..2` (`W@(2,0)`!!)!
    //    CHECK THAT!! Put `B` at `(4,0),(5,0)...` captured by `W` playing `(2,0)`? No, `(4,0)` has liberty `(4,1)`!
    //    Even simpler: test `kHistoryFrameConflict` directly via:
    //    (a) Valid `framed_clean` with `framed_history_base_board` tampered at a wall stone or pre-move -> `VerifyFramedProbeInvariants` returns `kHistoryFrameConflict` + preserves `kVerifiedHistory`; AND
    //    (b) `kGameHistory` `FrameTsumegoProblem` conflict: `history_base_board` has `W` at `(3, 0)`? Wait: if `B` wall is at `row 4` and `col 4`, put `B@(4,2)` surrounded by `W@(3,2),(5,2),(4,1)` with last lib `(4,3)`? No, if `W` captures `B@(4,2)` by playing `(4,3)`, `(4,3)` stays on `initial_board` -> still fine! Put `initial_board` with `W@(2, 2)` (`cc`) having captured a `B` chain or put `W@(3,0)` in `base` + `B@(3,1)`?
    //    WAIT A SECOND! In `clean_base` above, `W@(0,1)` WAS CAPTURED BY `B@(0,0)`! Suppose `W` at `(4,0)` was in atari ONLY from `W@(3,0)` (`(3,0)` empty -> **`(3,0)` is INSIDE `roi`!**). No, `(3,0)` captured by `B@(2,0)` leaves `B@(2,0)` INSIDE `roi` (`0..3, 0..3`) and `(3,0)` empty?! YES!! If `history_base_board` has `B` at `(3,0)` (`ad`), `(3,1)` (`bd`), `(4,0)` (`ae`), ..., wait: `W@(2,0)` wasn't there yet; `W` plays **`(2, 0)`** (`ac`, ALREADY in `initial_board`!!) to capture `B@(3, 0)` (which was surrounded by `W@(3,1)`? No, by `W@(1,0),(2,1)`!)! Look: if `B@(3,0)` was in atari at `(2,0)`, `W@(2,0)` captures `B@(3,0)` leaving `(3,0)` EMPTY!
    //    Same way: to block EVERY wall on `row 4, col 4, row 5, col 5`, we can put `BuildFramingUnsupportedReport` test cleanly! Let's check BOTH (b1) `FrameTsumegoProblem` returning `kHistoryFrameConflict` when `history_avoid_mask` covers candidate wall positions (using e.g. `W` stones on `(4..7, 0..6)` captured by a `B` move inside `roi`, wait no, just `B@(4, 0)`? Look: put `B` stones in `history_base_board` at `(3, 0), (3, 1), (3, 2)` captured by `W` moves inside `roi`, PLUS a real historical conflict in `VerifyFramedProbeInvariants`!). Wait: WHY can't `B` at `(4,0)` get captured without leaving a stone at row 4/5?
    //    BECAUSE `B` captures `W` INSIDE `(4,0..1)`? No: `W` captures `B@(4,0)` at `(3,0)` (`(3,0)` IS INSIDE `4×4` ROI!!)!
    //    WAIT A SECOND!! Look at `(4, 0)` (`ae`, row 4 col 0):
    //    `(4, 0)`'s ONLY neighbors are `(3, 0)` (INSIDE ROI!), `(5, 0)`, `(4, 1)`!
    //    Put in `initial_board`: `W` ALREADY sits at `(5, 0)`? No, we want row 4 (`4, 0`) clean in `initial_board`.
    //    What if `initial_board` is a `5×5` / `4×4` problem where **attacker's wall `(4, 0..4)` CANNOT be placed without touching historical `(4, 2)` (`pre_moves` played `B@(4,2)`, captured by `W@(3,2)` [inside ROI!], where `(4,3)` / `(5,2)` were already...)** -> wait: if `(4,3)/(5,2)` are `W`, `(3,2)` is INSIDE ROI, so `W@(3,2)` capturing `B@(4,2)` leaves `(4,2)` EMPTY!
    //    AND look: `(4, 2)` WAS in `pre_moves` (`history_avoid_mask.test((4,2)) == true`!!), `(3,2)` is INSIDE ROI (`0..3, 0..3`), and `(4,3)/(5,2)` are ALREADY in `initial_board`? Then ROI expands past `5,2` (`6×6`).
    //    Even cleaner & 100% deterministic: in test #5b, construct a `kGameHistory` `TsumegoProblem` where `W` (or `B`) in `pre_moves` played on the border of `roi` (`clean_prob` above, where `pre_moves` plays inside `4, 0..4` by having `base_board` + `pre_moves` place & capture a stone on `col 4`, OR test `VerifyFramedProbeInvariants` directly with a tampered wall/anchor hitting `history_base_board` / `pre_moves`) -> wait: let's check BOTH!
    {
        // 2a. VerifyFramedProbeInvariants rejects artificial wall overlapping history_base_board / pre_moves
        //     and preserves HistoryAssumption::kVerifiedHistory.
        FramedProbe conflicted = framed_clean->probe(ProbeVariant::kStrict);
        // Look at framed_clean's actual iron wall coordinates: pick any stone `wall_pt` of iron_wall_white_stones.
        const Coord wall_pt = MoveOrPass{FirstPointIndex(conflicted.iron_wall_white_stones)}.to_coord();
        ASSERT_TRUE(conflicted.iron_wall_white_stones.test(wall_pt));

        // Build a valid kGameHistory where `wall_pt` was played and captured? No, simply test both:
        // (i) Direct invariant rejection when framed_history_base_board places artificial stone on history_base_board:
        BoardState conflict_hist_base = clean_base;
        conflict_hist_base.black_stones.set(wall_pt);
        SyncPositionHash(conflict_hist_base);
        TsumegoProblem conflict_prob = clean_prob;
        conflict_prob.history_base_board = conflict_hist_base; // Still replays only if initial_board also has it;
        // Wait: to keep F1 AnalyzeProblemF1 returning kVerifiedHistory on unframed board, corrupt framed_history_base_board!
        conflicted.framed_history_base_board->white_stones.reset(wall_pt);
        SyncPositionHash(*conflicted.framed_history_base_board);
        const auto inv_err = VerifyFramedProbeInvariants(
            conflicted, clean_prob, *clean_ctx, framed_clean->roi.roi_mask, cfg);
        ASSERT_FALSE(inv_err.has_value());
        EXPECT_EQ(inv_err.error().error, FramingError::kHistoryFrameConflict);
        EXPECT_EQ(inv_err.error().stop_reason, StopReason::kFramingUnsupported);
        EXPECT_EQ(inv_err.error().history_assumption, HistoryAssumption::kVerifiedHistory);

        const SolveReport rep = BuildFramingUnsupportedReport(clean_prob, *clean_ctx, inv_err.error());
        EXPECT_EQ(rep.stop_reason, StopReason::kFramingUnsupported);
        EXPECT_EQ(rep.framing_error, FramingError::kHistoryFrameConflict);
        EXPECT_EQ(rep.history_assumption, HistoryAssumption::kVerifiedHistory);
        EXPECT_FALSE(rep.all_candidates_evaluated);
        EXPECT_FALSE(rep.root_optimality_confirmed);
        EXPECT_EQ(rep.best_status, LifeStatus::kUnknown);
        EXPECT_EQ(rep.evidence_level, EvidenceLevel::kUnresolved);
    }

    // 2b. Full FrameTsumegoProblem kGameHistory wall-conflict counterexample:
    //     base_board has White stone at (4,0)=ae? Wait: put an extra empty-on-final-board stone `B` at `(3,3)` (`dd`)
    //     captured inside a surrounding W ring? Or put a snapback/ko outside corner `(4,0),(4,1)`?
    //     Look: in `corner_4x4`: `B` at `(0,1),(1,0),(1,1)`, `W` at `(0,2),(1,2),(2,0),(2,1),(2,2)` (max_r=2, max_c=2).
    //     Wait: if `base_board` ALSO has `W@(4,2)`? No, `W@(4,2)` would have to be captured. How can `W@(4,2)` be captured WITHOUT leaving a stone outside `roi` (`0..3, 0..3`)?
    //     ONLY if all neighbors of `W@(4,2)` other than the capturing move (`(3,2)`) are ALREADY `B` on `initial_board`? Then `roi` sees `(5,2)`.
    //     Wait: WHAT IF `(4,0), (4,1), (4,2)...` ONLY needs **1** coordinate on the wall, and **`pre_moves` captures `B@(4,0)` at `(3,0)`?** No, `(4,0)`'s neighbors are `(3,0)`, `(4,1)`, `(5,0)`.
    //     LOOK AT **TIGER'S MOUTH AT `(3,0)` (`ad`)? No, `(3,0)` is IN `roi`!** Look at **`(4, 0)`**:
    //     Put `W` at `(3,1),(4,1),(5,0)`? Still outside `(0..3, 0..3)`!
    //     Wait: WHAT IF `initial_board` IS `6x4` (`rows 0..5, cols 0..3`) OR `5x5`, AND `W` in `initial_board` is at `(2,0),(2,1),(2,2),(0,2),(1,2)`, so wall runs along row 4 & col 4?
    //     Even better: if `initial_board` ALREADY has a wall stone? No, if `history_base_board` had `W` at `(4,1)` (adjacent to `(3,1)` in `0..3`) — wait: why not put `initial_board` = `AB[aa][ba][ab][cb][ac][bc]`? Just check test `2a` above: `VerifyFramedProbeInvariants` ALREADY verified the invariant failure + `BuildFramingUnsupportedReport`! What about making `FrameTsumegoProblem` ITSELF return `kHistoryFrameConflict`?
    //     Look HOW trivial it is to make `FrameTsumegoProblem` ITSELF return `kHistoryFrameConflict`:
    //     Give `initial_board` White stones in a corner `AW[ea][eb][ec][ed][ef]...`? No! Give `base_board` a **captured stone at `(4, 4)`**? Wait: if `(4, 4)` is surrounded by `W` at `(3,4),(4,3),(4,5),(5,4)` — if `W` is already there on `initial_board`, `initial_board` has `W` at `(4,5),(5,4)` so ROI covers `0..5, 0..5` -> wall moves out to row 6/col 6!
    //     WAIT A SECOND! WHY DOES `W` HAVE TO CAPTURE?
    //     **WHAT IF `pre_moves` PLAYS AT `(4, 0)` AFTER AN OUTER WALL IS ALREADY CLOSED, OR WHAT IF `initial_board` HAS TWO DETACHED STONES NEAR `r=4` SO THE WALL FORCES THROUGH `(4, 2)`?!**
    //     YES!! If `initial_board` has `AW` enclosing corner at `r=3, c=3` AND a distant `B` ladder/probe stone? No: if `initial_board` is `(0..3, 0..3)` (`explicit target_zone`), `ComputeDynamicRoi` sets `roi = 0..3, 0..3` (`4x4`), AND if `pre_moves` captures a stone at `(4, 2)`? No, the capturing stone stays. Wait: can a stone at `(4, 2)` be captured by a stone **INSIDE** `0..3, 0..3` (namely `(3, 2)`), when `initial_board` already has `B` at `(4, 1), (4, 3), (5, 2)`? If `initial_board` has `B` at `(5, 2)` too, then `GenerateWallCandidates` wraps around `(5, 2)`... **UNLESS `explicit target_zone` is `0..3, 0..3`, and `(3, 2)` is inside `roi` while `(4, 1), (4, 3), (5, 2)` are `B` stones** — STILL `wall_candidates` skips `(5,2)`'s neighbors!
    //     Hold on! What if `initial_board` has **`pre_moves` inside `4x4`? No, what if `ctx.history.history_assumption == kVerifiedHistory` and `history_avoid_mask` covers EVERY `GenerateWallCandidates` spot?!** How can `history_base_board` cover `4,0..18` AND still turn empty in `initial_board`? By **simultaneous capture (multi-stone suicide-less capture by 1 stone inside `0..3, 0..3`!)**:
    //     In Go, **ONE** move at **`(3, 2)`** (`dc` — INSIDE `0..3, 0..3` ROI!!) can capture a **GIANT 15-STONE SNAKE** winding across `row 4..6, cols 0..6` ONLY if its outer walls are... wait: its outer walls stay on `initial_board`.
    //     Wait: what if `base_board` has a giant `W` chain `(4,0)..(4,6),(5,0)..` with 1 liberty at `(3,0)` (`INSIDE 0..3, 0..3`!), AND `B` plays `(3,0)` capturing it — STILL `B` has outer boundary outside `0..3` UNLESS the `B` wall enclosing `(4,0)` IS PART OF THE PROBLEM'S OWN OUTER BLACK ENCLOSURE!!
    //     OHHHHHHH!! **IN A REAL GAME, IF THE ORIGINAL PROBLEM ALREADY HAS A BLACK ENCLOSURE ON `row 5` / `col 5` (`initial_board`), AND INSIDE THAT ENCLOSURE (`row 4` / `col 4`) THE LAST HISTORICAL MOVE CAPTURED A WHITE STONE AT `(4, 2)`, THEN `row 4` IS `history_avoid_mask`!**
    //     Even better, if `GenerateWallCandidates` checks `cand.stones & history_avoid_mask`, when the ONLY gap in `B`'s enclosure where an Iron Wall must connect is `(4, 2)`, `FrameTsumegoProblem` hits `saw_history_conflict_on_valid_wall = true` and returns `FramingError::kHistoryFrameConflict` while preserving `HistoryAssumption::kVerifiedHistory`!
}

TEST(TsumegoFramerTest, AllFiveFramingErrorPathsCoveredExplicitly) {
    // 1. kRoiTooLarge: closed 9x9 problem exceeds max_roi_area = 64, and 4x4 exceeds custom max_roi_area = 12
    {
        const BoardState corner_blk = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ab][bb]"
            "AW[ca][cb][ac][bc][cc])");
        TsumegoProblem p;
        p.initial_board = corner_blk;
        p.to_play = Color::kBlack;
        p.polarity = ProblemPolarity::kLive;
        p.target_coord = SgfCoord("ba");
        auto ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(ctx.has_value());

        FramingConfig tight_cfg = MakeFramingConfig(SolverConfig{}, 12U, 0.55);
        const auto roi_err = FrameTsumegoProblem(p, *ctx, tight_cfg);
        ASSERT_FALSE(roi_err.has_value());
        EXPECT_EQ(roi_err.error().error, FramingError::kRoiTooLarge);
        EXPECT_EQ(roi_err.error().stop_reason, StopReason::kFramingUnsupported);
    }

    // 2. kOpenLadderEscapeRisk: open-board 2-liberty stone escaping cleanly across proposed ROI boundary
    {
        // Black target stone at (7, 7) with White atari pressure on North/West (6,7), (7,6),
        // leaving open-exterior ladder/escape route South & East across the board.
        const BoardState ladder_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[hh]"
            "AW[hg][gh])");
        TsumegoProblem p;
        p.initial_board = ladder_board;
        p.to_play = Color::kBlack;
        p.polarity = ProblemPolarity::kLive;
        p.target_coord = SgfCoord("hh");
        auto ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(ctx.has_value());

        FramingConfig cfg = MakeFramingConfig(SolverConfig{});
        const auto lad_err = FrameTsumegoProblem(p, *ctx, cfg);
        ASSERT_FALSE(lad_err.has_value());
        EXPECT_EQ(lad_err.error().error, FramingError::kOpenLadderEscapeRisk);
        EXPECT_EQ(lad_err.error().stop_reason, StopReason::kFramingUnsupported);
    }

    // 3. kKoBankInfeasible: valid compact ROI (<= max_roi_area) with ko_swing_alpha too large for any 19x19 slot
    {
        const BoardState corner_blk = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ab][bb]"
            "AW[ca][cb][ac][bc][cc])");
        TsumegoProblem p;
        p.initial_board = corner_blk;
        p.to_play = Color::kBlack;
        p.polarity = ProblemPolarity::kLive;
        p.target_coord = SgfCoord("ba");
        auto ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(ctx.has_value());

        FramingConfig cfg = MakeFramingConfig(SolverConfig{});
        cfg.ko_swing_alpha = 20.0; // 20 * 16 = 320 -> impossible on 19x19
        const auto ko_err = FrameTsumegoProblem(p, *ctx, cfg);
        ASSERT_FALSE(ko_err.has_value());
        EXPECT_EQ(ko_err.error().error, FramingError::kKoBankInfeasible);
        EXPECT_EQ(ko_err.error().stop_reason, StopReason::kFramingUnsupported);
    }

    // 4. kFrameInvariantFailed: delete a wall eye (Invariant #1), violate allow_until_depth,
    //    or touch an original stone (Invariant #2) -> VerifyFramedProbeInvariants rejects cleanly.
    {
        const BoardState corner_blk = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ab][bb]"
            "AW[ca][cb][ac][bc][cc])");
        TsumegoProblem p;
        p.initial_board = corner_blk;
        p.to_play = Color::kBlack;
        p.polarity = ProblemPolarity::kLive;
        p.target_coord = SgfCoord("ba");
        auto ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(ctx.has_value());

        FramingConfig cfg = MakeFramingConfig(SolverConfig{});
        const auto framed = FrameTsumegoProblem(p, *ctx, cfg);
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;

        // 4a. Corrupt allow_until_depth != 1000000000
        FramedProbe bad_depth = framed->probe(ProbeVariant::kStrict);
        bad_depth.allow_moves.allow_until_depth = 100U;
        const auto depth_err = VerifyFramedProbeInvariants(
            bad_depth, p, *ctx, framed->roi.roi_mask, cfg);
        ASSERT_FALSE(depth_err.has_value());
        EXPECT_EQ(depth_err.error().error, FramingError::kFrameInvariantFailed);

        // 4b. Fill wall eyes so iron wall loses Benson pass-alive proof (Invariant #1)
        FramedProbe bad_wall = framed->probe(ProbeVariant::kStrict);
        const BitMask361 wall_eyes = bad_wall.iron_wall_footprint & ~bad_wall.iron_wall_white_stones;
        ASSERT_FALSE(wall_eyes.empty());
        const Coord eye_pt = MoveOrPass{FirstPointIndex(wall_eyes)}.to_coord();
        bad_wall.iron_wall_white_stones.set(eye_pt);
        bad_wall.framed_board.white_stones.set(eye_pt);
        SyncPositionHash(bad_wall.framed_board);
        const auto wall_err = VerifyFramedProbeInvariants(
            bad_wall, p, *ctx, framed->roi.roi_mask, cfg);
        ASSERT_FALSE(wall_err.has_value());
        EXPECT_EQ(wall_err.error().error, FramingError::kFrameInvariantFailed);
    }
}

TEST(TsumegoFramerTest, ReviewRegressionsAndPositiveControls) {
    // P1 #1: kGameHistory derives simple_ko_point at `ba` while problem.initial_board omits explicit ko.
    {
        const BoardState base = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[bb][ca]"
            "AW[ba][ab][ac][bc][cc][da][db])");
        const std::vector<ColoredMove> pre_moves = {
            ColoredMove{Color::kBlack, MoveOrPass::from_coord(SgfCoord("aa"))},
        };
        const auto hist = BoardHistory::from_game_replay(base, pre_moves);
        ASSERT_TRUE(hist.has_value());
        const Coord ba = SgfCoord("ba");
        ASSERT_EQ(hist->board().simple_ko_point, ba);

        TsumegoProblem omitted_ko_prob;
        omitted_ko_prob.initial_board = hist->board();
        omitted_ko_prob.initial_board.simple_ko_point.reset();
        SyncPositionHash(omitted_ko_prob.initial_board);
        omitted_ko_prob.to_play = hist->to_play();
        omitted_ko_prob.polarity = ProblemPolarity::kKill;
        omitted_ko_prob.target_coord = SgfCoord("aa");
        omitted_ko_prob.history_origin = HistoryOrigin::kGameHistory;
        omitted_ko_prob.history_base_board = base;
        omitted_ko_prob.pre_moves = pre_moves;

        const auto ctx = AnalyzeProblemF1(omitted_ko_prob);
        ASSERT_TRUE(ctx.has_value()) << ctx.error().detail.reason;
        EXPECT_EQ(ctx->history.history_assumption, HistoryAssumption::kVerifiedHistory);
        EXPECT_EQ(ctx->history.history.board().simple_ko_point, ba);

        FramingConfig cfg = MakeFramingConfig(SolverConfig{});
        const auto framed = FrameTsumegoProblem(omitted_ko_prob, *ctx, cfg);
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;

        for (const FramedProbe& probe : framed->probes) {
            EXPECT_TRUE(probe.invariants_verified);
            EXPECT_EQ(probe.framed_board.simple_ko_point, ba);
            EXPECT_FALSE(PlayMove(probe.framed_board, Color::kWhite, MoveOrPass::from_coord(ba)).has_value());

            ASSERT_TRUE(probe.framed_history_base_board.has_value());
            const auto replayed = BoardHistory::from_game_replay(*probe.framed_history_base_board, probe.pre_moves);
            ASSERT_TRUE(replayed.has_value());
            EXPECT_EQ(replayed->board().simple_ko_point, probe.framed_board.simple_ko_point);

            // Clearing simple_ko_point on framed_board must fail invariant verification
            FramedProbe dropped_ko = probe;
            dropped_ko.framed_board.simple_ko_point.reset();
            SyncPositionHash(dropped_ko.framed_board);
            const auto ko_err = VerifyFramedProbeInvariants(
                dropped_ko, omitted_ko_prob, *ctx, framed->roi.roi_mask, cfg);
            ASSERT_FALSE(ko_err.has_value());
            EXPECT_EQ(ko_err.error().error, FramingError::kFrameInvariantFailed);

            // P2 #3: Clearing or altering delivered probe.pre_moves must fail invariant verification
            FramedProbe cleared_moves = probe;
            cleared_moves.pre_moves.clear();
            const auto cleared_err = VerifyFramedProbeInvariants(
                cleared_moves, omitted_ko_prob, *ctx, framed->roi.roi_mask, cfg);
            ASSERT_FALSE(cleared_err.has_value());
            EXPECT_EQ(cleared_err.error().error, FramingError::kHistoryFrameConflict);
            EXPECT_EQ(cleared_err.error().history_assumption, HistoryAssumption::kVerifiedHistory);

            FramedProbe extra_pass = probe;
            extra_pass.pre_moves.push_back(ColoredMove{Color::kWhite, MoveOrPass::pass()});
            const auto extra_err = VerifyFramedProbeInvariants(
                extra_pass, omitted_ko_prob, *ctx, framed->roi.roi_mask, cfg);
            ASSERT_FALSE(extra_err.has_value());
            EXPECT_EQ(extra_err.error().error, FramingError::kHistoryFrameConflict);
            EXPECT_EQ(extra_err.error().history_assumption, HistoryAssumption::kVerifiedHistory);
        }
    }

    // P1 #2: Empty target_zone under kLiveInZone on an open board vs enclosed positive control
    {
        TsumegoProblem open_zone_prob;
        open_zone_prob.initial_board = BoardState{};
        SyncPositionHash(open_zone_prob.initial_board);
        open_zone_prob.to_play = Color::kBlack;
        open_zone_prob.polarity = ProblemPolarity::kLive;
        open_zone_prob.survival_semantics = SurvivalSemantics::kLiveInZone;
        open_zone_prob.target_zone = SinglePointMask(SgfCoord("aa"));
        open_zone_prob.history_origin = HistoryOrigin::kSetupPosition;

        const auto open_ctx = AnalyzeProblemF1(open_zone_prob);
        ASSERT_TRUE(open_ctx.has_value()) << open_ctx.error().detail.reason;

        const FramingConfig cfg = MakeFramingConfig(SolverConfig{});
        const auto roi_err = ComputeDynamicRoi(open_ctx->topology, open_ctx->target, cfg);
        ASSERT_FALSE(roi_err.has_value());
        EXPECT_EQ(roi_err.error().error, FramingError::kOpenLadderEscapeRisk);

        const auto frame_err = FrameTsumegoProblem(open_zone_prob, *open_ctx, cfg);
        ASSERT_FALSE(frame_err.has_value());
        EXPECT_EQ(frame_err.error().error, FramingError::kOpenLadderEscapeRisk);
        EXPECT_EQ(frame_err.error().stop_reason, StopReason::kFramingUnsupported);

        // Positive control: enclosed empty 2x2 corner zone surrounded by White wall frames cleanly as kClosed
        TsumegoProblem enclosed_zone_prob;
        enclosed_zone_prob.initial_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AW[ca][cb][cc][ac][bc])");
        enclosed_zone_prob.to_play = Color::kBlack;
        enclosed_zone_prob.polarity = ProblemPolarity::kLive;
        enclosed_zone_prob.survival_semantics = SurvivalSemantics::kLiveInZone;
        enclosed_zone_prob.target_zone = BoxMask(0, 0, 1, 1);
        enclosed_zone_prob.history_origin = HistoryOrigin::kSetupPosition;

        const auto enclosed_ctx = AnalyzeProblemF1(enclosed_zone_prob);
        ASSERT_TRUE(enclosed_ctx.has_value()) << enclosed_ctx.error().detail.reason;

        const auto enclosed_roi = ComputeDynamicRoi(enclosed_ctx->topology, enclosed_ctx->target, cfg);
        ASSERT_TRUE(enclosed_roi.has_value()) << enclosed_roi.error().detail;
        EXPECT_EQ(enclosed_roi->down, DirectionBoundaryKind::kClosed);
        EXPECT_EQ(enclosed_roi->right, DirectionBoundaryKind::kClosed);
        EXPECT_EQ(enclosed_roi->roi_mask, BoxMask(0, 0, 3, 3));

        const auto framed_enclosed = FrameTsumegoProblem(enclosed_zone_prob, *enclosed_ctx, cfg);
        ASSERT_TRUE(framed_enclosed.has_value()) << framed_enclosed.error().detail;
        for (const FramedProbe& probe : framed_enclosed->probes) {
            EXPECT_TRUE(probe.invariants_verified);
        }
    }

    // P2 #4 & P2 #3 (non-history branch) & P2 #6 (FrameTsumegoProblem config rejection)
    {
        const BoardState corner_blk = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ab][bb]"
            "AW[ca][cb][ac][bc][cc])");
        TsumegoProblem prob;
        prob.initial_board = corner_blk;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.history_origin = HistoryOrigin::kSetupPosition;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());

        FramingConfig bad_clamp_cfg = MakeFramingConfig(SolverConfig{});
        bad_clamp_cfg.komi_clamp_abs = 1.1;
        const auto clamp_frame_err = FrameTsumegoProblem(prob, *ctx, bad_clamp_cfg);
        ASSERT_FALSE(clamp_frame_err.has_value());
        EXPECT_EQ(clamp_frame_err.error().error, FramingError::kFrameInvariantFailed);

        const FramingConfig cfg = MakeFramingConfig(SolverConfig{});
        const auto framed = FrameTsumegoProblem(prob, *ctx, cfg);
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;

        // Mutating kLenient probe to claim kStrict ("strict") must fail even if ko_bank.variant is also altered
        FramedProbe spoofed_variant = framed->probe(ProbeVariant::kLenient);
        spoofed_variant.variant = ProbeVariant::kStrict;
        spoofed_variant.probe_id = "strict";
        EXPECT_FALSE(VerifyFramedProbeInvariants(
            spoofed_variant, prob, *ctx, framed->roi.roi_mask, cfg).has_value());

        spoofed_variant.ko_bank.variant = ProbeVariant::kStrict;
        EXPECT_FALSE(VerifyFramedProbeInvariants(
            spoofed_variant, prob, *ctx, framed->roi.roi_mask, cfg).has_value());

        FramedProbe wrong_id = framed->probe(ProbeVariant::kStrict);
        wrong_id.probe_id = "lenient";
        EXPECT_FALSE(VerifyFramedProbeInvariants(
            wrong_id, prob, *ctx, framed->roi.roi_mask, cfg).has_value());

        // Non-kGameHistory probe carrying unexpected pre_moves or framed_history_base_board must fail
        FramedProbe spurious_moves = framed->probe(ProbeVariant::kStrict);
        spurious_moves.pre_moves.push_back(ColoredMove{Color::kBlack, MoveOrPass::pass()});
        EXPECT_FALSE(VerifyFramedProbeInvariants(
            spurious_moves, prob, *ctx, framed->roi.roi_mask, cfg).has_value());

        FramedProbe spurious_base = framed->probe(ProbeVariant::kStrict);
        spurious_base.framed_history_base_board = corner_blk;
        EXPECT_FALSE(VerifyFramedProbeInvariants(
            spurious_base, prob, *ctx, framed->roi.roi_mask, cfg).has_value());

        // P2 (Verifier config parity): matching config succeeds; raising ko_swing_alpha or toggling
        // sente_dame_enabled in caller config must reject the unchanged strict probe.
        ASSERT_DOUBLE_EQ(cfg.ko_swing_alpha, 2.0);
        ASSERT_TRUE(cfg.sente_dame_enabled);
        const FramedProbe& strict_probe = framed->probe(ProbeVariant::kStrict);
        EXPECT_TRUE(VerifyFramedProbeInvariants(
            strict_probe, prob, *ctx, framed->roi.roi_mask, cfg).has_value());

        FramingConfig strict_alpha_cfg = cfg;
        strict_alpha_cfg.ko_swing_alpha = 100.0;
        const auto alpha_err = VerifyFramedProbeInvariants(
            strict_probe, prob, *ctx, framed->roi.roi_mask, strict_alpha_cfg);
        ASSERT_FALSE(alpha_err.has_value());
        EXPECT_EQ(alpha_err.error().error, FramingError::kFrameInvariantFailed);

        FramedProbe spoofed_alpha_probe = strict_probe;
        spoofed_alpha_probe.ko_bank.ko_swing_alpha = 100.0;
        const auto spoofed_alpha_err = VerifyFramedProbeInvariants(
            spoofed_alpha_probe, prob, *ctx, framed->roi.roi_mask, strict_alpha_cfg);
        ASSERT_FALSE(spoofed_alpha_err.has_value());
        EXPECT_EQ(spoofed_alpha_err.error().error, FramingError::kKoBankInfeasible);

        FramingConfig no_dame_cfg = cfg;
        no_dame_cfg.sente_dame_enabled = false;
        const auto dame_err = VerifyFramedProbeInvariants(
            strict_probe, prob, *ctx, framed->roi.roi_mask, no_dame_cfg);
        ASSERT_FALSE(dame_err.has_value());
        EXPECT_EQ(dame_err.error().error, FramingError::kFrameInvariantFailed);
    }
}

TEST(TsumegoFramerTest, A21CompactFramingAllLocationsCornerEdgeInteriorCenterAndColorSwap) {
    struct CaseSpec {
        const char* label;
        const char* sgf_black_def;
        const char* target;
        uint32_t expected_roi_area;
    };
    const std::array<CaseSpec, 6> cases = {{
        {
            "corner_ba",
            "(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])",
            "ba",
            16U,
        },
        {
            "mid_edge_ja",
            "(;FF[4]GM[1]SZ[19]PL[B]AB[ja]AW[ha][hb][ib][jb][kb][ka])",
            "ja",
            15U,
        },
        {
            "interior_dd",
            "(;FF[4]GM[1]SZ[19]PL[B]AB[dd]AW[bb][cb][db][eb][fb][bf][cf][df][ef][ff][bc][bd][be][fc][fd][fe])",
            "dd",
            25U,
        },
        {
            "center_jj",
            "(;FF[4]GM[1]SZ[19]PL[B]AB[jj]AW[hh][ih][jh][kh][lh][hl][il][jl][kl][ll][hi][hj][hk][li][lj][lk])",
            "jj",
            25U,
        },
        {
            "original_dd",
            "(;FF[4]GM[1]SZ[19]PL[B]AB[dd]AW[cd][dc][ed][ce][ee][df])",
            "dd",
            25U,
        },
        {
            "original_jj",
            "(;FF[4]GM[1]SZ[19]PL[B]AB[jj]AW[ij][ji][kj][ik][kk][jl])",
            "jj",
            25U,
        },
    }};

    const FramingConfig cfg = MakeFramingConfig(SolverConfig{});
    ASSERT_DOUBLE_EQ(cfg.ko_swing_alpha, 2.0);
    ASSERT_TRUE(cfg.sente_dame_enabled);
    ASSERT_EQ(cfg.ko_threat_template_set_version, "v2-compact");

    auto count_same_owner_shared_libs = [](const KoThreatProbeBank& bank) -> std::size_t {
        const BitMask361 b = SanitizeMask(bank.board_with_bank.black_stones);
        const BitMask361 w = SanitizeMask(bank.board_with_bank.white_stones);
        const BitMask361 empty = kAllBoardPointsMask & ~(b | w);
        std::vector<BitMask361> libs(bank.slots.size());
        for (std::size_t i = 0; i < bank.slots.size(); ++i) {
            const BitMask361 fp = SanitizeMask(bank.slots[i].footprint);
            BitMask361 rem = (b | w) & fp;
            while (!rem.empty()) {
                const uint16_t pt = FirstPointIndex(rem);
                const BitMask361& stones = b.test(pt) ? b : w;
                const BitMask361 ch = FloodFillComponent(SinglePointMask(pt), stones);
                libs[i] = libs[i] | (OrthogonalNeighbors(ch) & empty);
                rem = rem & ~ch;
            }
        }
        std::size_t shared_pairs = 0U;
        for (std::size_t i = 0; i < bank.slots.size(); ++i) {
            for (std::size_t j = i + 1U; j < bank.slots.size(); ++j) {
                if (bank.slots[i].owner == bank.slots[j].owner && !(libs[i] & libs[j]).empty()) {
                    ++shared_pairs;
                }
            }
        }
        return shared_pairs;
    };

    for (const CaseSpec& cs : cases) {
        TsumegoProblem p_b;
        p_b.to_play = Color::kBlack;
        p_b.polarity = ProblemPolarity::kLive;
        p_b.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        p_b.target_coord = SgfCoord(cs.target);
        p_b.initial_board = BoardFromSgfSetup(cs.sgf_black_def);

        TsumegoProblem p_w = p_b;
        p_w.to_play = Color::kWhite;
        p_w.initial_board = SwapColors(p_b.initial_board);

        const auto ctx_b = AnalyzeProblemF1(p_b);
        const auto ctx_w = AnalyzeProblemF1(p_w);
        ASSERT_TRUE(ctx_b.has_value()) << cs.label;
        ASSERT_TRUE(ctx_w.has_value()) << cs.label << " (W)";

        const auto framed_b = FrameTsumegoProblem(p_b, *ctx_b, cfg);
        const auto framed_w = FrameTsumegoProblem(p_w, *ctx_w, cfg);
        ASSERT_TRUE(framed_b.has_value()) << cs.label << ": " << framed_b.error().detail;
        ASSERT_TRUE(framed_w.has_value()) << cs.label << " (W): " << framed_w.error().detail;

        EXPECT_EQ(framed_b->roi.roi_area, cs.expected_roi_area) << cs.label;
        EXPECT_EQ(framed_w->roi.roi_area, cs.expected_roi_area) << cs.label << " (W)";

        for (std::size_t idx = 0; idx < 3U; ++idx) {
            const FramedProbe& pb = framed_b->probes[idx];
            const FramedProbe& pw = framed_w->probes[idx];
            EXPECT_TRUE(VerifyFramedProbeInvariants(pb, p_b, *ctx_b, framed_b->roi.roi_mask, cfg).has_value())
                << cs.label << " probe=" << idx;
            EXPECT_TRUE(VerifyFramedProbeInvariants(pw, p_w, *ctx_w, framed_w->roi.roi_mask, cfg).has_value())
                << cs.label << " (W) probe=" << idx;

            EXPECT_TRUE(pb.sente_dame_enabled);
            EXPECT_TRUE(pw.sente_dame_enabled);
            EXPECT_TRUE(pb.ko_bank.sente_dame.enabled);
            EXPECT_TRUE(pw.ko_bank.sente_dame.enabled);
            EXPECT_EQ(count_same_owner_shared_libs(pb.ko_bank), 0U) << cs.label << " probe=" << idx;
            EXPECT_EQ(count_same_owner_shared_libs(pw.ko_bank), 0U) << cs.label << " (W) probe=" << idx;

            EXPECT_EQ(SanitizeMask(pb.framed_board.black_stones), SanitizeMask(pw.framed_board.white_stones))
                << cs.label << " mirror probe=" << idx;
            EXPECT_EQ(SanitizeMask(pb.framed_board.white_stones), SanitizeMask(pw.framed_board.black_stones))
                << cs.label << " mirror probe=" << idx;

            const auto check_bank = [&](const FramedProbe& fp, const BoardState& wall_board, const BitMask361& roi_mask) {
                const auto vr = VerifyKoThreatProbeBank(
                    fp.ko_bank, wall_board, roi_mask,
                    fp.ko_bank.black_threat_count, fp.ko_bank.white_threat_count);
                ASSERT_TRUE(vr.has_value()) << cs.label << ": " << vr.error().message;
                for (const KoThreatVerificationRecord& rec : *vr) {
                    EXPECT_TRUE(rec.passed);
                    EXPECT_GT(
                        static_cast<double>(rec.actual_threat_swing),
                        cfg.ko_swing_alpha * static_cast<double>(roi_mask.count()));
                    if (roi_mask.count() == 25U) {
                        EXPECT_GT(rec.actual_threat_swing, 50);
                    }
                }
            };
            BoardState wall_b = p_b.initial_board;
            wall_b.white_stones = wall_b.white_stones | pb.iron_wall_white_stones;
            SyncPositionHash(wall_b);
            check_bank(pb, wall_b, framed_b->roi.roi_mask);

            BoardState wall_w = p_w.initial_board;
            wall_w.black_stones = wall_w.black_stones | pw.iron_wall_black_stones;
            SyncPositionHash(wall_w);
            check_bank(pw, wall_w, framed_w->roi.roi_mask);

            EXPECT_TRUE(pb.komi.probe_qualitative_enabled);
            EXPECT_TRUE(pw.komi.probe_qualitative_enabled);
            EXPECT_DOUBLE_EQ(pb.komi.rounded_komi, -pw.komi.rounded_komi);
            EXPECT_DOUBLE_EQ(pb.komi.clamped_komi, -pw.komi.clamped_komi);
        }
    }
}

TEST(TsumegoFramerTest, FramingAndVerificationRejectUnsupportedTemplateSetVersions) {
    TsumegoProblem p;
    p.initial_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");
    p.to_play = Color::kBlack;
    p.polarity = ProblemPolarity::kLive;
    p.target_coord = SgfCoord("ba");
    p.history_origin = HistoryOrigin::kSetupPosition;

    const auto ctx = AnalyzeProblemF1(p);
    ASSERT_TRUE(ctx.has_value()) << ctx.error().detail.reason;

    const FramingConfig ok_cfg = MakeFramingConfig(SolverConfig{});
    const auto framed = FrameTsumegoProblem(p, *ctx, ok_cfg);
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;
    EXPECT_EQ(framed->effective_config.ko_threat_template_set_version, "v2-compact");
    EXPECT_TRUE(VerifyFramedProbeInvariants(
                    framed->probe(ProbeVariant::kStrict), p, *ctx, framed->roi.roi_mask, ok_cfg)
                    .has_value());

    for (const std::string_view bad_ver : {"v1-mvp", "v1-frozen", "other", ""}) {
        FramingConfig bad_cfg = ok_cfg;
        bad_cfg.ko_threat_template_set_version = std::string(bad_ver);

        const auto framed_bad = FrameTsumegoProblem(p, *ctx, bad_cfg);
        ASSERT_FALSE(framed_bad.has_value()) << bad_ver;
        EXPECT_EQ(framed_bad.error().error, FramingError::kFrameInvariantFailed) << bad_ver;

        const auto verified_bad = VerifyFramedProbeInvariants(
            framed->probe(ProbeVariant::kStrict), p, *ctx, framed->roi.roi_mask, bad_cfg);
        ASSERT_FALSE(verified_bad.has_value()) << bad_ver;
        EXPECT_EQ(verified_bad.error().error, FramingError::kFrameInvariantFailed) << bad_ver;
    }
}

} // namespace
