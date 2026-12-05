#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "common/board_history.hpp"
#include "common/board_state.hpp"
#include "common/sgf_codec.hpp"

namespace {

using namespace tsumego::v1;

void ExpectSgfNodeEqual(const SgfNode& lhs, const SgfNode& rhs) {
    EXPECT_EQ(lhs.move, rhs.move);
    EXPECT_EQ(lhs.add_black, rhs.add_black);
    EXPECT_EQ(lhs.add_white, rhs.add_white);
    EXPECT_EQ(lhs.add_empty, rhs.add_empty);
    EXPECT_EQ(lhs.player_to_move, rhs.player_to_move);
    EXPECT_EQ(lhs.comment, rhs.comment);
    EXPECT_EQ(lhs.squares, rhs.squares);
    EXPECT_EQ(lhs.triangles, rhs.triangles);
    EXPECT_EQ(lhs.marks, rhs.marks);
    ASSERT_EQ(lhs.labels.size(), rhs.labels.size());
    for (std::size_t i = 0; i < lhs.labels.size(); ++i) {
        EXPECT_EQ(lhs.labels[i].coord, rhs.labels[i].coord);
        EXPECT_EQ(lhs.labels[i].text, rhs.labels[i].text);
    }
    ASSERT_EQ(lhs.children.size(), rhs.children.size());
    for (std::size_t i = 0; i < lhs.children.size(); ++i) {
        ExpectSgfNodeEqual(lhs.children[i], rhs.children[i]);
    }
}

void ExpectSgfTreeEqual(const SgfTree& lhs, const SgfTree& rhs) {
    EXPECT_EQ(lhs.board_size, rhs.board_size);
    EXPECT_EQ(lhs.game_comment, rhs.game_comment);
    ExpectSgfNodeEqual(lhs.root, rhs.root);
}

TEST(SgfCodecTest, All361CoordsAndPassRoundTripBetweenSgfAndGtp) {
    for (uint8_t row = 0; row < kDefaultBoardSize; ++row) {
        for (uint8_t col = 0; col < kDefaultBoardSize; ++col) {
            const Coord c{.row = row, .col = col};

            const auto sgf = FormatSgfCoord(c);
            ASSERT_TRUE(sgf.has_value());
            const auto parsed_sgf = ParseSgfCoord(*sgf);
            ASSERT_TRUE(parsed_sgf.has_value());
            EXPECT_EQ(*parsed_sgf, c);

            const auto gtp = FormatGtpCoord(c);
            ASSERT_TRUE(gtp.has_value());
            const auto parsed_gtp = ParseGtpCoord(*gtp);
            ASSERT_TRUE(parsed_gtp.has_value());
            EXPECT_EQ(*parsed_gtp, c);

            // Lowercase GTP acceptance
            std::string lower_gtp = *gtp;
            lower_gtp[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(lower_gtp[0])));
            const auto parsed_lower_gtp = ParseGtpCoord(lower_gtp);
            ASSERT_TRUE(parsed_lower_gtp.has_value());
            EXPECT_EQ(*parsed_lower_gtp, c);
        }
    }

    // Explicit anchor points (docs & task.md)
    EXPECT_EQ(*FormatSgfCoord(Coord{0, 0}), "aa");
    EXPECT_EQ(*FormatGtpCoord(Coord{0, 0}), "A19");
    EXPECT_EQ(*FormatSgfCoord(Coord{18, 18}), "ss");
    EXPECT_EQ(*FormatGtpCoord(Coord{18, 18}), "T1");
    EXPECT_EQ(*FormatSgfCoord(Coord{1, 2}), "cb");
    EXPECT_EQ(*FormatGtpCoord(Coord{1, 2}), "C18");
    EXPECT_EQ(*FormatSgfCoord(Coord{3, 15}), "pd");
    EXPECT_EQ(*FormatGtpCoord(Coord{3, 15}), "Q16");
    EXPECT_EQ(*FormatSgfCoord(Coord{0, 7}), "ha");
    EXPECT_EQ(*FormatGtpCoord(Coord{0, 7}), "H19");
    EXPECT_EQ(*FormatSgfCoord(Coord{0, 8}), "ia");
    EXPECT_EQ(*FormatGtpCoord(Coord{0, 8}), "J19");

    // Pass parsing & formatting
    EXPECT_EQ(*ParseSgfMove(""), MoveOrPass::pass());
    EXPECT_EQ(*ParseSgfMove("tt"), MoveOrPass::pass());
    EXPECT_EQ(*ParseSgfMove("pass"), MoveOrPass::pass());
    EXPECT_EQ(*FormatSgfMove(MoveOrPass::pass()), "");
    EXPECT_EQ(*ParseGtpMove("pass"), MoveOrPass::pass());
    EXPECT_EQ(*ParseGtpMove("PASS"), MoveOrPass::pass());
    EXPECT_EQ(*FormatGtpMove(MoveOrPass::pass()), "pass");
    EXPECT_EQ((*ParseSgfMove("cb")).index, MoveOrPass::from_coord(Coord{1, 2}).index);
    EXPECT_EQ((*ParseGtpMove("C18")).index, MoveOrPass::from_coord(Coord{1, 2}).index);

    // Invalid SGF & GTP coordinates, plus non-19 MoveOrPass rejection
    for (const std::string_view bad_sgf :
         std::array<std::string_view, 6>{"", "a", "aaa", "at", "ta", "a1"}) {
        EXPECT_FALSE(ParseSgfCoord(bad_sgf).has_value());
    }
    for (const std::string_view bad_gtp :
         std::array<std::string_view, 7>{"", "I10", "i10", "A0", "A01", "A20", "U10"}) {
        EXPECT_FALSE(ParseGtpCoord(bad_gtp).has_value());
    }
    for (const std::string_view mv : std::array<std::string_view, 3>{"aa", "yy", ""}) {
        const auto res = ParseSgfMove(mv, 25);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, SgfErrorCode::kInvalidBoardSize);
    }
}

TEST(SgfCodecTest, Non19BoardSizePreservedForF1RejectionAndInvalidSizesRejected) {
    for (const std::pair<std::string_view, uint8_t> tc : std::array<std::pair<std::string_view, uint8_t>, 7>{{
             {"(;FF[4]GM[1]SZ[9]PL[B]AB[cc][dd];W[tt];B[])", 9},
             {"(;FF[4]GM[1]SZ[13]PL[W]AB[dd];B[tt])", 13},
             {"(;FF[4]GM[1]SZ[25]PL[B]AB[aa][yy])", 25},
             {"(;SZ[25];B[aa])", 25},
             {"(;SZ[25];B[yy])", 25},
             {"(;FF[4]SZ[25];B[yy];W[])", 25},
             {"(;FF[4]GM[1]SZ[13:13]PL[B]AB[dd])", 13},
         }}) {
        const auto parsed = ParseSgf(tc.first);
        ASSERT_TRUE(parsed.has_value()) << "Failed SGF: " << tc.first;
        EXPECT_EQ(parsed->board_size, tc.second);

        // Non-19 trees cannot be exported silently after dropping non-19 move properties
        const auto exported = SerializeSgf(*parsed);
        ASSERT_FALSE(exported.has_value()) << "Unexpectedly serialized non-19 SGF: " << tc.first;
        EXPECT_EQ(exported.error().code, SgfErrorCode::kInvalidBoardSize);

        const auto setup = ExtractSgfRootSetup(*parsed);
        ASSERT_TRUE(setup.has_value());
        EXPECT_EQ(setup->board.board_size, tc.second);

        // Downstream F1 / BoardState / History rejects non-19 boards with kInvalidProblemConfig
        EXPECT_EQ(ValidateBoardState(setup->board).error().code,
                  BoardErrorCode::kUnsupportedBoardSize);

        TsumegoProblem prob;
        prob.initial_board = setup->board;
        prob.to_play = setup->player_to_move.value_or(Color::kBlack);
        prob.history_origin = HistoryOrigin::kSetupPosition;
        const auto hist_res = ResolveProblemHistory(prob);
        ASSERT_FALSE(hist_res.has_value());
        EXPECT_EQ(hist_res.error().stop_reason, StopReason::kInvalidProblemConfig);
    }

    // Directly constructed non-19 SgfTree must also fail SerializeSgf with kInvalidBoardSize
    for (const uint8_t non19 : std::array<uint8_t, 2>{13, 25}) {
        SgfTree tree;
        tree.board_size = non19;
        const auto res = SerializeSgf(tree);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, SgfErrorCode::kInvalidBoardSize);
    }

    // Actual out-of-bounds move on SZ[25] still returns kCoordOutOfRange
    {
        const auto oob = ParseSgf("(;SZ[25];B[zz])");
        ASSERT_FALSE(oob.has_value());
        EXPECT_EQ(oob.error().code, SgfErrorCode::kCoordOutOfRange);
    }

    // SZ appearing after AB on root node must still govern root coordinate bounds
    {
        const auto ok_after = ParseSgf("(;AB[dd]SZ[13]PL[B])");
        ASSERT_TRUE(ok_after.has_value());
        EXPECT_EQ(ok_after->board_size, 13U);

        const auto out_of_bounds_after = ParseSgf("(;AB[jj]SZ[9]PL[B])");
        ASSERT_FALSE(out_of_bounds_after.has_value());
        EXPECT_EQ(out_of_bounds_after.error().code, SgfErrorCode::kCoordOutOfRange);
    }

    // Invalid SZ, non-root SZ, non-Go GM, unsupported FF
    for (const std::string_view bad_sgf : std::array<std::string_view, 7>{
             "(;FF[4]GM[1]SZ[0])",
             "(;FF[4]GM[1]SZ[53])",
             "(;FF[4]GM[1]SZ[19:13])",
             "(;FF[4]GM[1]SZ[19];B[aa]SZ[19])",
             "(;FF[4]GM[2]SZ[19])",
             "(;FF[5]GM[1]SZ[19])",
             "(;FF[4]GM[1]SZ[9]AB[jj])",
         }) {
        EXPECT_FALSE(ParseSgf(bad_sgf).has_value()) << "Accepted invalid SGF: " << bad_sgf;
    }
}

TEST(SgfCodecTest, EscapedCharactersAndSoftLinebreaksRoundTripLosslessly) {
    const std::string raw_sgf =
        "(;FF[4]GM[1]SZ[19]CA[UTF-8]"
        "GC[Header with \\] bracket, \\\\ backslash, and \\\nsoft-break 中文]"
        "PL[B]AB[aa]"
        "LB[cb:1\\:a\\]b\\\\c][db:note\\\r\nhere]"
        "C[Root [nested\\] \\\\end\r\nline2])";

    const auto parsed = ParseSgf(raw_sgf);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->game_comment, "Header with ] bracket, \\ backslash, and soft-break 中文");
    EXPECT_EQ(parsed->root.comment, "Root [nested] \\end\nline2");
    ASSERT_EQ(parsed->root.labels.size(), 2U);
    EXPECT_EQ(parsed->root.labels[0].coord, (Coord{1, 2}));
    EXPECT_EQ(parsed->root.labels[0].text, "1:a]b\\c");
    EXPECT_EQ(parsed->root.labels[1].coord, (Coord{1, 3}));
    EXPECT_EQ(parsed->root.labels[1].text, "notehere");

    const auto serialized = SerializeSgf(*parsed);
    ASSERT_TRUE(serialized.has_value());
    const auto reparsed = ParseSgf(*serialized);
    ASSERT_TRUE(reparsed.has_value());
    ExpectSgfTreeEqual(*parsed, *reparsed);
}

TEST(SgfCodecTest, BranchingVariationsAndVisualMarkersSqLbTrMaRoundTrip) {
    SgfTree tree;
    tree.board_size = 19;
    tree.game_comment = "WP-1 & WP-6a marker check";
    tree.root.player_to_move = Color::kBlack;
    tree.root.add_black = {Coord{0, 2}, Coord{1, 2}, Coord{2, 2}};
    tree.root.add_white = {Coord{0, 4}, Coord{1, 4}};
    tree.root.add_empty = {Coord{0, 0}};
    tree.root.squares = {Coord{0, 2}, Coord{1, 2}};
    tree.root.triangles = {Coord{1, 3}};
    tree.root.marks = {Coord{2, 3}, Coord{3, 3}};
    tree.root.labels = {
        SgfLabel{.coord = Coord{1, 3}, .text = "1"},
        SgfLabel{.coord = Coord{2, 3}, .text = "2:trap]"},
    };
    tree.root.comment = "Root comment";

    // Main line: B[db] -> W[] (pass) -> B[eb] (with 2 sub-variations)
    SgfNode b1;
    b1.move = ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{1, 3})};
    b1.comment = "Proving move";
    b1.triangles = {Coord{1, 3}};

    SgfNode w_pass;
    w_pass.move = ColoredMove{.color = Color::kWhite, .move = MoveOrPass::pass()};
    w_pass.comment = "Opponent passes";

    SgfNode b2_a;
    b2_a.move = ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{1, 4})};
    b2_a.labels = {SgfLabel{.coord = Coord{1, 4}, .text = "A"}};

    SgfNode b2_b;
    b2_b.move = ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{2, 4})};
    b2_b.marks = {Coord{2, 4}};

    w_pass.children.push_back(std::move(b2_a));
    w_pass.children.push_back(std::move(b2_b));
    b1.children.push_back(std::move(w_pass));

    // Side variation from root: B[dc] -> W[ec]
    SgfNode var_fail;
    var_fail.move = ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{2, 3})};
    var_fail.comment = "Refuted";
    SgfNode var_reply;
    var_reply.move = ColoredMove{.color = Color::kWhite, .move = MoveOrPass::from_coord(Coord{2, 4})};
    var_fail.children.push_back(std::move(var_reply));

    tree.root.children.push_back(std::move(b1));
    tree.root.children.push_back(std::move(var_fail));

    const auto serialized = SerializeSgf(tree);
    ASSERT_TRUE(serialized.has_value());
    EXPECT_NE(serialized->find("SQ[ca][cb]"), std::string::npos);
    EXPECT_NE(serialized->find("TR[db]"), std::string::npos);
    EXPECT_NE(serialized->find("MA[dc][dd]"), std::string::npos);
    EXPECT_NE(serialized->find("LB[db:1][dc:2\\:trap\\]]"), std::string::npos);
    EXPECT_NE(serialized->find(";W[]"), std::string::npos);
    EXPECT_NE(serialized->find("(;B[eb]"), std::string::npos);
    EXPECT_NE(serialized->find("(;B[dc]"), std::string::npos);

    const auto reparsed = ParseSgf(*serialized);
    ASSERT_TRUE(reparsed.has_value());
    ExpectSgfTreeEqual(tree, *reparsed);

    // Docs corner-two-eyes flat SGF integration check
    const std::string_view corner_two_eyes =
        "(;FF[4]GM[1]SZ[19]PL[B]AB[aa][ba][ca][da][ea][ab][cb][eb][ac][bc][cc][dc][ec])";
    const auto c2e_tree = ParseSgf(corner_two_eyes);
    ASSERT_TRUE(c2e_tree.has_value());
    const auto c2e_setup = ExtractSgfRootSetup(*c2e_tree);
    ASSERT_TRUE(c2e_setup.has_value());
    EXPECT_EQ(c2e_setup->board.black_stones.count(), 13U);
    EXPECT_EQ(c2e_setup->player_to_move, Color::kBlack);

    TsumegoProblem p;
    p.initial_board = c2e_setup->board;
    p.to_play = *c2e_setup->player_to_move;
    p.history_origin = HistoryOrigin::kSetupPosition;
    const auto hist = ResolveProblemHistory(p);
    ASSERT_TRUE(hist.has_value());
    EXPECT_EQ(hist->history_assumption, HistoryAssumption::kFreshSetup);
}

TEST(SgfCodecTest, ZeroCopySubstringSliceCompressedPointListsAndBenignMetadata) {
    // Backed by a buffer with non-SGF trailing bytes immediately after the string_view slice
    const std::string backing =
        "PREFIX(;FF[4]GM[1]SZ[19]CA[UTF-8]AP[Sabaki:0.52\\]beta]RU[chinese-ogs]KM[7.5]"
        "PL[B]AB[aa:cb]SQ[da:eb];W[tt])GARBAGE_NOT_NULL_TERMINATED";
    const std::string_view slice =
        std::string_view(backing).substr(6U, backing.find(")GARBAGE") + 1U - 6U);

    const auto parsed = ParseSgf(slice);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->board_size, 19U);
    EXPECT_EQ(parsed->root.player_to_move, Color::kBlack);
    // Rectangle [aa:cb] = row 0..1, col 0..2 => 6 stones
    EXPECT_EQ(parsed->root.add_black.size(), 6U);
    EXPECT_EQ(parsed->root.squares.size(), 4U);
    ASSERT_EQ(parsed->root.children.size(), 1U);
    ASSERT_TRUE(parsed->root.children[0].move.has_value());
    EXPECT_EQ(parsed->root.children[0].move->color, Color::kWhite);
    EXPECT_TRUE(parsed->root.children[0].move->move.is_pass());

    // Multi-tree collection parsing on un-terminated slice
    const std::string multi = "(;SZ[19]PL[B]AB[aa])  (;SZ[19]PL[W]AW[ss])END";
    const auto collection = ParseSgfCollection(std::string_view(multi).substr(0U, multi.size() - 3U));
    ASSERT_TRUE(collection.has_value());
    ASSERT_EQ(collection->size(), 2U);
    EXPECT_EQ((*collection)[0].root.add_black, (std::vector<Coord>{Coord{0, 0}}));
    EXPECT_EQ((*collection)[1].root.add_white, (std::vector<Coord>{Coord{18, 18}}));
}

TEST(SgfCodecTest, MalformedSgfAndInvalidTreeSerializationRejected) {
    for (const std::string_view bad : std::array<std::string_view, 12>{
             "",
             "   ",
             "()",
             "(;SZ[19]C[unterminated)",
             "(;SZ[19]C[trailing escape\\",
             "(;SZ[19]PL[B]) extra",
             "(;SZ[19]PL[B]PL[W])",
             "(;SZ[19];B[aa]W[bb])",
             "(;SZ[19]AB[aa]B[bb])",
             "(;SZ[19]AB[aa]AW[aa])",
             "(;SZ[19]AB[])",
             "(;SZ[19]LB[aa])",
         }) {
        EXPECT_FALSE(ParseSgf(bad).has_value()) << "Accepted malformed SGF: " << bad;
    }

    // Invalid SerializeSgf inputs
    {
        SgfTree bad_size;
        bad_size.board_size = 0;
        EXPECT_FALSE(SerializeSgf(bad_size).has_value());
    }
    {
        SgfTree mixed;
        mixed.root.add_black = {Coord{0, 0}};
        mixed.root.move = ColoredMove{.color = Color::kBlack, .move = MoveOrPass::pass()};
        EXPECT_FALSE(SerializeSgf(mixed).has_value());
    }
    {
        SgfTree bad_player;
        bad_player.root.player_to_move = Color::kEmpty;
        EXPECT_FALSE(SerializeSgf(bad_player).has_value());
    }
    {
        SgfTree bad_coord;
        bad_coord.root.squares = {Coord{19, 0}};
        EXPECT_FALSE(SerializeSgf(bad_coord).has_value());
    }
}

TEST(SgfCodecTest, Utf8CharsetHeaderEmittedAndValidatedOnChineseCommentsAndLabels) {
    const auto parsed = ParseSgf("(;CA[UTF-8]C[黑先]LB[aa:活])");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->root.comment, "黑先");
    ASSERT_EQ(parsed->root.labels.size(), 1U);
    EXPECT_EQ(parsed->root.labels[0].coord, (Coord{0, 0}));
    EXPECT_EQ(parsed->root.labels[0].text, "活");

    const auto serialized = SerializeSgf(*parsed);
    ASSERT_TRUE(serialized.has_value());
    EXPECT_NE(serialized->find("CA[UTF-8]"), std::string::npos);
    EXPECT_NE(serialized->find("C[黑先]"), std::string::npos);
    EXPECT_NE(serialized->find("LB[aa:活]"), std::string::npos);

    const auto reparsed = ParseSgf(*serialized);
    ASSERT_TRUE(reparsed.has_value());
    ExpectSgfTreeEqual(*parsed, *reparsed);

    // CA appearing after C/LB on root still governs root text validation
    {
        const auto reordered = ParseSgf("(;C[黑先]CA[UTF-8])");
        ASSERT_TRUE(reordered.has_value());
        EXPECT_EQ(reordered->root.comment, "黑先");
    }

    // FF[4] specifies ISO-8859-1 when CA is omitted; identical bytes C3 A9 must yield
    // the exact same text ("Ã©") for omitted CA and explicit CA[ISO-8859-1], vs "é" under CA[UTF-8].
    {
        const std::string raw_bytes = "\xC3\xA9";
        const std::string omitted_sgf =
            "(;FF[4]GM[1]SZ[19]C[" + raw_bytes + "]LB[aa:" + raw_bytes + "])";
        const std::string explicit_latin1_sgf =
            "(;FF[4]GM[1]SZ[19]CA[ISO-8859-1]C[" + raw_bytes + "]LB[aa:" + raw_bytes + "])";
        const std::string explicit_utf8_sgf =
            "(;FF[4]GM[1]SZ[19]CA[UTF-8]C[" + raw_bytes + "]LB[aa:" + raw_bytes + "])";

        const auto omitted = ParseSgf(omitted_sgf);
        const auto explicit_latin1 = ParseSgf(explicit_latin1_sgf);
        const auto explicit_utf8 = ParseSgf(explicit_utf8_sgf);
        ASSERT_TRUE(omitted.has_value());
        ASSERT_TRUE(explicit_latin1.has_value());
        ASSERT_TRUE(explicit_utf8.has_value());

        EXPECT_EQ(omitted->root.comment, explicit_latin1->root.comment);
        EXPECT_EQ(omitted->root.comment, "\xC3\x83\xC2\xA9");
        EXPECT_EQ(explicit_utf8->root.comment, "\xC3\xA9");

        ASSERT_EQ(omitted->root.labels.size(), 1U);
        ASSERT_EQ(explicit_latin1->root.labels.size(), 1U);
        ASSERT_EQ(explicit_utf8->root.labels.size(), 1U);
        EXPECT_EQ(omitted->root.labels[0].text, explicit_latin1->root.labels[0].text);
        EXPECT_EQ(omitted->root.labels[0].text, "\xC3\x83\xC2\xA9");
        EXPECT_EQ(explicit_utf8->root.labels[0].text, "\xC3\xA9");

        const auto omitted_exported = SerializeSgf(*omitted);
        ASSERT_TRUE(omitted_exported.has_value());
        EXPECT_NE(omitted_exported->find("CA[UTF-8]"), std::string::npos);
        const auto reparsed_latin1 = ParseSgf(*omitted_exported);
        ASSERT_TRUE(reparsed_latin1.has_value());
        ExpectSgfTreeEqual(*omitted, *reparsed_latin1);
    }

    // Latin-1 transcodes to UTF-8 and re-exports with CA[UTF-8]
    {
        const std::string latin1_sgf = std::string("(;C[caf") + "\xE9" + "])";
        const auto latin1_parsed = ParseSgf(latin1_sgf);
        ASSERT_TRUE(latin1_parsed.has_value());
        EXPECT_EQ(latin1_parsed->root.comment, "caf\xC3\xA9");

        const auto latin1_exported = SerializeSgf(*latin1_parsed);
        ASSERT_TRUE(latin1_exported.has_value());
        EXPECT_NE(latin1_exported->find("CA[UTF-8]"), std::string::npos);
        EXPECT_NE(latin1_exported->find("C[caf\xC3\xA9]"), std::string::npos);
    }

    // Unsupported charset, non-root CA, invalid UTF-8 input, and invalid UTF-8 tree
    {
        const auto gb = ParseSgf("(;CA[GB18030]C[abc])");
        ASSERT_FALSE(gb.has_value());
        EXPECT_EQ(gb.error().code, SgfErrorCode::kUnsupportedFormatOrGame);

        const auto non_root_ca = ParseSgf("(;SZ[19];B[aa]CA[UTF-8])");
        ASSERT_FALSE(non_root_ca.has_value());
        EXPECT_EQ(non_root_ca.error().code, SgfErrorCode::kUnsupportedFormatOrGame);

        const auto bad_utf8_in = ParseSgf(std::string("(;CA[UTF-8]C[") + "\xFF\xFE" + "])");
        ASSERT_FALSE(bad_utf8_in.has_value());
        EXPECT_EQ(bad_utf8_in.error().code, SgfErrorCode::kUnsupportedFormatOrGame);

        SgfTree bad_utf8_tree;
        bad_utf8_tree.root.comment = "\xFF\xFE";
        const auto bad_export = SerializeSgf(bad_utf8_tree);
        ASSERT_FALSE(bad_export.has_value());
        EXPECT_EQ(bad_export.error().code, SgfErrorCode::kUnsupportedFormatOrGame);
    }
}

TEST(SgfCodecTest, SerializeSgfRejectsConflictingSetupStonesAndDuplicateLabels) {
    // Directly constructed AB/AW same-point conflict
    {
        SgfTree tree;
        tree.root.add_black = {Coord{0, 0}};
        tree.root.add_white = {Coord{0, 0}};
        const auto res = SerializeSgf(tree);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, SgfErrorCode::kConflictingSetupStones);

        const auto setup = ExtractSgfRootSetup(tree);
        ASSERT_FALSE(setup.has_value());
        EXPECT_EQ(setup.error().code, SgfErrorCode::kConflictingSetupStones);
    }

    // Directly constructed AB/AE and AW/AE conflicts
    {
        SgfTree ab_ae;
        ab_ae.root.add_black = {Coord{1, 1}};
        ab_ae.root.add_empty = {Coord{1, 1}};
        const auto res1 = SerializeSgf(ab_ae);
        ASSERT_FALSE(res1.has_value());
        EXPECT_EQ(res1.error().code, SgfErrorCode::kConflictingSetupStones);

        SgfTree aw_ae;
        aw_ae.root.add_white = {Coord{2, 2}};
        aw_ae.root.add_empty = {Coord{2, 2}};
        const auto res2 = SerializeSgf(aw_ae);
        ASSERT_FALSE(res2.has_value());
        EXPECT_EQ(res2.error().code, SgfErrorCode::kConflictingSetupStones);
    }

    // Duplicate coordinates inside AB and SQ
    {
        SgfTree dup_ab;
        dup_ab.root.add_black = {Coord{0, 0}, Coord{0, 0}};
        const auto res1 = SerializeSgf(dup_ab);
        ASSERT_FALSE(res1.has_value());
        EXPECT_EQ(res1.error().code, SgfErrorCode::kConflictingSetupStones);

        SgfTree dup_sq;
        dup_sq.root.squares = {Coord{3, 3}, Coord{3, 3}};
        const auto res2 = SerializeSgf(dup_sq);
        ASSERT_FALSE(res2.has_value());
        EXPECT_EQ(res2.error().code, SgfErrorCode::kConflictingSetupStones);
    }

    // Directly constructed same-point dual labels LB[aa:a][aa:b] on root and child node
    {
        SgfTree root_dup_lb;
        root_dup_lb.root.labels = {
            SgfLabel{.coord = Coord{0, 0}, .text = "a"},
            SgfLabel{.coord = Coord{0, 0}, .text = "b"},
        };
        const auto res_root = SerializeSgf(root_dup_lb);
        ASSERT_FALSE(res_root.has_value());
        EXPECT_EQ(res_root.error().code, SgfErrorCode::kInvalidLabel);

        SgfTree child_dup_lb;
        SgfNode child;
        child.move = ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{3, 3})};
        child.labels = {
            SgfLabel{.coord = Coord{0, 0}, .text = "a"},
            SgfLabel{.coord = Coord{0, 0}, .text = "b"},
        };
        child_dup_lb.root.children.push_back(std::move(child));
        const auto res_child = SerializeSgf(child_dup_lb);
        ASSERT_FALSE(res_child.has_value());
        EXPECT_EQ(res_child.error().code, SgfErrorCode::kInvalidLabel);
    }
}

TEST(SgfCodecTest, TextVsSimpleTextWhitespaceSemanticsFollowFf4Spec) {
    // Directly assert parsed fields without relying on serialize/parse round-trip
    const std::string sgf =
        "(;FF[4]GM[1]SZ[19]"
        "GC[g1\tg2\ng3]"
        "C[a\tb\nc\r\nd\\\ne\\\t!]"
        "LB[aa:x\ty\nz\r\nw\\\nq\\\t!])";

    const auto parsed = ParseSgf(sgf);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->game_comment, "g1 g2\ng3");
    EXPECT_EQ(parsed->root.comment, "a b\nc\nde !");
    ASSERT_EQ(parsed->root.labels.size(), 1U);
    EXPECT_EQ(parsed->root.labels[0].coord, (Coord{0, 0}));
    EXPECT_EQ(parsed->root.labels[0].text, "x y z wq !");
}

} // namespace
