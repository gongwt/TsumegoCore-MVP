#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <simdjson.h>

#include "engine/protocol_codec.hpp"

namespace {

using namespace tsumego::v1;
using json = nlohmann::json;

MoveOrPass Point(const std::uint8_t row, const std::uint8_t col) {
    return MoveOrPass::from_coord(Coord{row, col});
}

KataGoQuery SampleQuery(const Color defender = Color::kBlack) {
    KataGoQuery query;
    query.query_id = "q-1";
    query.initial_framed_board.black_stones.set(Coord{0, 0});  // A19
    query.initial_framed_board.black_stones.set(Coord{0, 1});  // B19
    query.initial_framed_board.white_stones.set(Coord{1, 0});  // A18
    query.moves = {ColoredMove{Color::kWhite, Point(1, 1)}};  // W B18
    query.initial_player = Color::kWhite;
    query.defender_color = defender;
    query.calibrated_komi = -3.5f;
    query.allow_moves_black = {Point(2, 2), MoveOrPass::pass()};  // C17
    query.allow_moves_white = {Point(3, 3)};                      // D16; the codec adds "pass"
    return query;
}

template <typename T>
bool Refused(const Expected<T, EngineError>& result, const EngineErrorCode code) {
    return !result.has_value() && result.error().code == code;
}

template <typename T>
std::string Message(const Expected<T, EngineError>& result) {
    return result.has_value() ? std::string() : result.error().message;
}

template <typename T>
std::optional<std::string> QueryId(const Expected<T, EngineError>& result) {
    return result.has_value() ? std::nullopt : result.error().query_id;
}

// The rules the engine substituted, when a refusal carries them.
template <typename T>
std::optional<std::string> ActualRules(const Expected<T, EngineError>& result) {
    return result.has_value() ? std::nullopt : result.error().actual_rules;
}

json Tensor(const float first, const float last) {
    // 361 values, BLACK's point of view; only the corners carry a signal so that the mirror is visible.
    json values = json::array();
    for (int index = 0; index < 361; ++index) {
        values.push_back(index == 0 ? first : index == 360 ? last : 0.0);
    }
    return values;
}

// A final package as v1.18.2 writes it (getAnalysisJson: alphabetical keys, absent false flags).
json FinalPackage(const std::string_view id = "q-1") {
    return {
        {"id", id},
        {"isDuringSearch", false},
        {"moveInfos", json::array({
            {{"edgeVisits", 6}, {"lcb", 0.5}, {"move", "C17"}, {"order", 0}, {"ownership", Tensor(0.5f, -0.125f)},
             {"prior", 0.25}, {"pv", json::array({"C17", "D16", "pass"})}, {"scoreLead", 1.5}, {"scoreStdev", 5.25},
             {"utility", 0.125}, {"visits", 7}, {"weight", 1.75}, {"winrate", 0.625}},
            {{"edgeVisits", 0}, {"move", "pass"}, {"order", 1}, {"prior", 0.125}, {"pv", json::array({"pass"})},
             {"scoreLead", -2.0}, {"visits", 1}, {"winrate", 0.5}},
        })},
        {"ownership", Tensor(0.25f, -0.75f)},
        {"rootInfo", {{"currentPlayer", "B"}, {"rawLead", 6.06651306}, {"scoreLead", 2.25}, {"symHash", "47E1EBDA"},
                      {"thisHash", "47E1EBDA"}, {"visits", 8}, {"weight", 45.00608325574784}, {"winrate", 0.75}}},
        {"turnNumber", 1},
    };
}

// ---- fixture ------------------------------------------------------------------------------------------------------
// Every case shares this fixture so that the suite has one name for the acceptance command's -R filter.
class ProtocolCodecTest : public ::testing::Test {
protected:
    Expected<KataGoPackage, EngineError> Parse(const std::string_view line, const KataGoQuery& query) {
        return ParseKataGoLine(parser_, line, query);
    }

    simdjson::ondemand::parser parser_;  // one parser for every line, as the reading coroutine will hold it
    const KataGoQuery black_ = SampleQuery(Color::kBlack);
    const KataGoQuery white_ = SampleQuery(Color::kWhite);
};


// ---- serialization --------------------------------------------------------------------------------
TEST_F(ProtocolCodecTest, LocationsRoundTripThroughGtpCoordinates) {
    EXPECT_EQ(ToKataGoLocation(MoveOrPass::pass()), "pass");
    EXPECT_EQ(ToKataGoLocation(Point(0, 0)), "A19");    // the top-left point
    EXPECT_EQ(ToKataGoLocation(Point(18, 18)), "T1");   // the bottom-right point
    EXPECT_EQ(ToKataGoLocation(Point(1, 2)), "C18");    // SGF cb
    EXPECT_EQ(ToKataGoLocation(Point(0, 8)), "J19");    // the column letters skip I
    EXPECT_EQ(ToKataGoLocation(Point(9, 9)), "K10");
    EXPECT_EQ(ToKataGoLocation(MoveOrPass{400}), "");
    for (std::uint16_t index = 0; index <= kPassMoveIndex; ++index) {
        EXPECT_EQ(FromKataGoLocation(ToKataGoLocation(MoveOrPass{index})), MoveOrPass{index});
    }
    for (const std::string_view text : {"", "I19", "A0", "A20", "U1", "a19", "PASS", "A1x", "A-1", "A09"}) {
        EXPECT_FALSE(FromKataGoLocation(text).has_value()) << text;
    }
}

TEST_F(ProtocolCodecTest, RequestStatesEveryLockedFieldAndNothingElse) {
    const auto text = SerializeKataGoQuery(SampleQuery());
    ASSERT_TRUE(text.has_value()) << Message(text);
    EXPECT_EQ(text->find('\n'), std::string::npos);
    const json request = json::parse(*text);
    std::set<std::string> keys;
    for (auto entry = request.begin(); entry != request.end(); ++entry) {
        keys.insert(entry.key());
    }
    // No focusMoves (absent from v1.18.2), no priority (the client owns the dispatch order).
    EXPECT_EQ(keys, (std::set<std::string>{"allowMoves", "boardXSize", "boardYSize", "id", "includeMovesOwnership",
                                           "includeOwnership", "initialPlayer", "initialStones", "komi", "maxVisits",
                                           "moves", "overrideSettings", "rules"}));
    EXPECT_EQ(request["id"].get<std::string>(), "q-1");
    EXPECT_EQ(request["rules"].get<std::string>(), "chinese-ogs");
    EXPECT_EQ(request["boardXSize"].get<int>(), 19);
    EXPECT_EQ(request["boardYSize"].get<int>(), 19);
    EXPECT_EQ(request["initialStones"], json::array({json::array({"B", "A19"}), json::array({"B", "B19"}),
                                                     json::array({"W", "A18"})}));
    EXPECT_EQ(request["moves"], json::array({json::array({"W", "B18"})}));
    EXPECT_EQ(request["initialPlayer"].get<std::string>(), "W");
    EXPECT_EQ(request["komi"].get<double>(), -3.5);
    EXPECT_EQ(request["maxVisits"].get<std::uint32_t>(), 800u);
    EXPECT_EQ(request["includeOwnership"].get<bool>(), true);
    EXPECT_EQ(request["includeMovesOwnership"].get<bool>(), true);
    EXPECT_EQ(request["allowMoves"], json::array({
        json{{"moves", json::array({"C17", "pass"})}, {"player", "B"}, {"untilDepth", 1000000000}},
        json{{"moves", json::array({"D16", "pass"})}, {"player", "W"}, {"untilDepth", 1000000000}},
    }));
    const json& settings = request["overrideSettings"];
    EXPECT_EQ(settings.size(), 1u);
    EXPECT_EQ(settings["wideRootNoise"], json::parse("0.08"));
}

TEST_F(ProtocolCodecTest, OptionalOverridesAndSwitchesAreWrittenAsGiven) {
    KataGoQuery query = SampleQuery();
    query.override_settings.root_policy_temperature = 1.1;
    query.override_settings.root_fpu_reduction_max = 0.25;
    query.override_settings.root_num_symmetries_to_sample = 2;
    query.include_ownership = false;
    query.include_moves_ownership = false;
    query.calibrated_komi = 400.0f;
    query.max_visits = 1;
    const auto text = SerializeKataGoQuery(query);
    ASSERT_TRUE(text.has_value()) << Message(text);
    const json request = json::parse(*text);
    EXPECT_EQ(request["overrideSettings"], (json{{"rootFpuReductionMax", 0.25}, {"rootNumSymmetriesToSample", 2},
                                                 {"rootPolicyTemperature", 1.1}, {"wideRootNoise", json::parse("0.08")}}));
    EXPECT_EQ(request["includeOwnership"].get<bool>(), false);
    EXPECT_EQ(request["includeMovesOwnership"].get<bool>(), false);
    EXPECT_EQ(request["komi"].get<double>(), 400.0);
    EXPECT_EQ(request["maxVisits"].get<std::uint32_t>(), 1u);
}

TEST_F(ProtocolCodecTest, AllowMovesAlwaysContainsPassForBothPlayers) {
    KataGoQuery query = SampleQuery();
    query.allow_moves_black = {Point(5, 5), Point(2, 2), Point(5, 5), MoveOrPass::pass()};
    query.allow_moves_white = {Point(0, 18), Point(18, 0)};
    const auto text = SerializeKataGoQuery(query);
    ASSERT_TRUE(text.has_value()) << Message(text);
    const json allowed = json::parse(*text)["allowMoves"];
    ASSERT_EQ(allowed.size(), 2u);
    // Canonical point order, no duplicates, pass last.
    EXPECT_EQ(allowed[0], (json{{"moves", json::array({"C17", "F14", "pass"})}, {"player", "B"}, {"untilDepth", 1000000000}}));
    EXPECT_EQ(allowed[1], (json{{"moves", json::array({"T19", "A1", "pass"})}, {"player", "W"}, {"untilDepth", 1000000000}}));
}

TEST_F(ProtocolCodecTest, UnrestrictedSearchOmitsAllowMoves) {
    KataGoQuery query = SampleQuery();
    query.allow_moves_black.clear();
    query.allow_moves_white.clear();
    const auto text = SerializeKataGoQuery(query);
    ASSERT_TRUE(text.has_value()) << Message(text);
    EXPECT_FALSE(json::parse(*text).contains("allowMoves"));
}

TEST_F(ProtocolCodecTest, OneSidedAllowListsAreRefused) {
    for (const bool empty_black : {true, false}) {
        KataGoQuery query = SampleQuery();
        (empty_black ? query.allow_moves_black : query.allow_moves_white).clear();
        const auto text = SerializeKataGoQuery(query);
        EXPECT_TRUE(Refused(text, EngineErrorCode::kProtocolError)) << Message(text);
        EXPECT_NE(Message(text).find("restricted together"), std::string::npos) << Message(text);
        EXPECT_EQ(QueryId(text), std::optional<std::string>("q-1"));
    }
}

TEST_F(ProtocolCodecTest, UntilDepthAcceptsOneAndOneBillionAndRefusesTheRest) {
    for (const std::uint32_t depth : {1U, 999U, 1000000000U}) {
        KataGoQuery query = SampleQuery();
        query.allow_until_depth = depth;
        const auto text = SerializeKataGoQuery(query);
        ASSERT_TRUE(text.has_value()) << depth << ": " << Message(text);
        const json request = json::parse(*text);
        ASSERT_EQ(request["allowMoves"].size(), 2u);
        for (const json& entry : request["allowMoves"]) {
            EXPECT_EQ(entry["untilDepth"].get<std::uint32_t>(), depth);
        }
    }
    for (const std::uint32_t depth : {0U, 1000000001U, 4000000000U}) {
        KataGoQuery query = SampleQuery();
        query.allow_until_depth = depth;
        const auto text = SerializeKataGoQuery(query);
        EXPECT_TRUE(Refused(text, EngineErrorCode::kProtocolError)) << depth << ": " << Message(text);
        EXPECT_NE(Message(text).find("allow_until_depth"), std::string::npos) << Message(text);
    }
}

TEST_F(ProtocolCodecTest, KomiStaysOnTheHalfIntegerGridInsidePlusMinus400) {
    for (const float komi : {0.0f, 0.5f, -0.5f, 7.0f, 400.0f, -400.0f}) {
        KataGoQuery query = SampleQuery();
        query.calibrated_komi = komi;
        const auto text = SerializeKataGoQuery(query);
        ASSERT_TRUE(text.has_value()) << komi << ": " << Message(text);
        EXPECT_EQ(json::parse(*text)["komi"].get<double>(), static_cast<double>(komi));
    }
    for (const float komi : {0.3f, 1.25f, 400.5f, -400.5f, std::numeric_limits<float>::quiet_NaN()}) {
        KataGoQuery query = SampleQuery();
        query.calibrated_komi = komi;
        const auto text = SerializeKataGoQuery(query);
        EXPECT_TRUE(Refused(text, EngineErrorCode::kProtocolError)) << komi << ": " << Message(text);
        EXPECT_NE(Message(text).find("calibrated_komi"), std::string::npos) << Message(text);
    }
}

TEST_F(ProtocolCodecTest, BrokenQueriesAreRefusedBeforeAnythingIsSent) {
    const auto check = [](const KataGoQuery& query, const std::string_view expected) {
        const auto text = SerializeKataGoQuery(query);
        EXPECT_TRUE(Refused(text, EngineErrorCode::kProtocolError)) << Message(text);
        EXPECT_NE(Message(text).find(expected), std::string::npos) << Message(text);
    };
    KataGoQuery query = SampleQuery();
    query.rules = "japanese";
    check(query, "rules");
    query = SampleQuery();
    query.query_id.clear();
    check(query, "query_id");
    query = SampleQuery();
    query.initial_framed_board.board_size = 9;
    check(query, "board_size");
    query = SampleQuery();
    query.initial_framed_board.white_stones.set(Coord{0, 0});
    check(query, "both colors");
    query = SampleQuery();
    query.moves.push_back(ColoredMove{Color::kEmpty, Point(0, 2)});
    check(query, "moves");
    query = SampleQuery();
    query.moves.push_back(ColoredMove{Color::kBlack, MoveOrPass{400}});
    check(query, "moves");
    query = SampleQuery();
    query.initial_player = Color::kEmpty;
    check(query, "initial_player");
    query = SampleQuery();
    query.defender_color = Color::kEmpty;
    check(query, "defender_color");
    query = SampleQuery();
    query.max_visits = 0;
    check(query, "max_visits");
    query = SampleQuery();
    query.allow_moves_black.push_back(MoveOrPass{362});
    check(query, "allow_moves_");
    query = SampleQuery();
    query.override_settings.wide_root_noise = -1.0f;
    check(query, "wide_root_noise");
    query = SampleQuery();
    query.override_settings.root_policy_temperature = std::numeric_limits<double>::infinity();
    check(query, "override settings");
}

TEST_F(ProtocolCodecTest, MovesAlternateFromInitialPlayerIncludingPass) {
    for (const Color first : {Color::kBlack, Color::kWhite}) {
        const Color second = OppositeColor(first);
        KataGoQuery query = SampleQuery();
        query.initial_player = first;
        query.moves.clear();
        EXPECT_TRUE(SerializeKataGoQuery(query).has_value());
        query.moves = {{first, Point(4, 4)}, {second, MoveOrPass::pass()}, {first, Point(5, 5)}};
        EXPECT_TRUE(SerializeKataGoQuery(query).has_value());

        for (ColoredMove& move : query.moves) {
            const Color original = move.color;
            move.color = OppositeColor(original);
            const auto result = SerializeKataGoQuery(query);
            ASSERT_FALSE(result.has_value());
            EXPECT_EQ(result.error().code, EngineErrorCode::kProtocolError);
            EXPECT_EQ(result.error().query_id, query.query_id);
            move.color = original;
        }
    }
}

TEST_F(ProtocolCodecTest, SerializationIsDeterministic) {
    const KataGoQuery query = SampleQuery();
    const auto first = SerializeKataGoQuery(query);
    const auto second = SerializeKataGoQuery(query);
    ASSERT_TRUE(first.has_value()) << Message(first);
    ASSERT_TRUE(second.has_value()) << Message(second);
    EXPECT_EQ(*first, *second);
}

// ---- parsing and defender view --------------------------------------------------------------------
TEST_F(ProtocolCodecTest, BlackDefenderKeepsTheEngineNumbers) {
    const auto package = Parse(FinalPackage().dump(), black_);
    ASSERT_TRUE(package.has_value()) << Message(package);
    EXPECT_FALSE(package->is_control_echo);
    EXPECT_EQ(package->id, "q-1");
    EXPECT_EQ(package->turn_number, 1);
    EXPECT_FALSE(package->is_during_search);
    const KataGoResult& result = package->result;
    EXPECT_FALSE(result.no_results);
    EXPECT_EQ(result.root_visits, 8u);
    EXPECT_DOUBLE_EQ(result.root_winrate_defender, 0.75);
    EXPECT_DOUBLE_EQ(result.root_score_lead_defender, 2.25);
    ASSERT_TRUE(result.root_ownership_defender.has_value());
    EXPECT_FLOAT_EQ((*result.root_ownership_defender)[0], 0.25f);
    EXPECT_FLOAT_EQ((*result.root_ownership_defender)[180], 0.0f);
    EXPECT_FLOAT_EQ((*result.root_ownership_defender)[360], -0.75f);
    ASSERT_EQ(result.move_infos.size(), 2u);
    const MoveEvalInfo& first = result.move_infos[0];
    EXPECT_EQ(first.move, Point(2, 2));  // C17
    EXPECT_EQ(first.visits, 7u);
    EXPECT_DOUBLE_EQ(first.winrate_defender, 0.625);
    EXPECT_DOUBLE_EQ(first.score_lead_defender, 1.5);
    EXPECT_DOUBLE_EQ(first.policy_prior, 0.25);
    EXPECT_EQ(first.pv, (std::vector<MoveOrPass>{Point(2, 2), Point(3, 3), MoveOrPass::pass()}));
    ASSERT_TRUE(first.ownership_defender.has_value());
    EXPECT_FLOAT_EQ((*first.ownership_defender)[0], 0.5f);
    EXPECT_FLOAT_EQ((*first.ownership_defender)[360], -0.125f);
    const MoveEvalInfo& second = result.move_infos[1];
    EXPECT_TRUE(second.move.is_pass());
    EXPECT_EQ(second.visits, 1u);
    EXPECT_DOUBLE_EQ(second.winrate_defender, 0.5);
    EXPECT_DOUBLE_EQ(second.score_lead_defender, -2.0);
    EXPECT_FALSE(second.ownership_defender.has_value());
    EXPECT_EQ(second.pv, (std::vector<MoveOrPass>{MoveOrPass::pass()}));
}

TEST_F(ProtocolCodecTest, WhiteDefenderSeesTheMirroredNumbers) {
    const auto package = Parse(FinalPackage().dump(), white_);
    ASSERT_TRUE(package.has_value()) << Message(package);
    const KataGoResult& result = package->result;
    EXPECT_DOUBLE_EQ(result.root_winrate_defender, 0.25);        // 1 - 0.75
    EXPECT_DOUBLE_EQ(result.root_score_lead_defender, -2.25);
    ASSERT_TRUE(result.root_ownership_defender.has_value());
    EXPECT_FLOAT_EQ((*result.root_ownership_defender)[0], -0.25f);
    EXPECT_FLOAT_EQ((*result.root_ownership_defender)[360], 0.75f);
    ASSERT_EQ(result.move_infos.size(), 2u);
    EXPECT_DOUBLE_EQ(result.move_infos[0].winrate_defender, 0.375);  // 1 - 0.625
    EXPECT_DOUBLE_EQ(result.move_infos[0].score_lead_defender, -1.5);
    ASSERT_TRUE(result.move_infos[0].ownership_defender.has_value());
    EXPECT_FLOAT_EQ((*result.move_infos[0].ownership_defender)[0], -0.5f);
    EXPECT_FLOAT_EQ((*result.move_infos[0].ownership_defender)[360], 0.125f);
    EXPECT_DOUBLE_EQ(result.move_infos[1].winrate_defender, 0.5);  // 1 - 0.5 stays 0.5
    EXPECT_DOUBLE_EQ(result.move_infos[1].score_lead_defender, 2.0);
    // Counts, priors and lines of play do not depend on the point of view.
    EXPECT_EQ(result.root_visits, 8u);
    EXPECT_EQ(result.move_infos[0].visits, 7u);
    EXPECT_DOUBLE_EQ(result.move_infos[0].policy_prior, 0.25);
    EXPECT_EQ(result.move_infos[0].pv, (std::vector<MoveOrPass>{Point(2, 2), Point(3, 3), MoveOrPass::pass()}));
}

TEST_F(ProtocolCodecTest, FollowUpPackageBindsTheNewRootWithoutMoveInfos) {
    // A single-step follow-up describes the opponent's replies; the adapter binds the new root to (m, p).
    json with_empty_list = {
        {"id", "q-1"}, {"isDuringSearch", false}, {"moveInfos", json::array()}, {"ownership", Tensor(-0.5f, 0.125f)},
        {"rootInfo", {{"currentPlayer", "W"}, {"scoreLead", -0.75}, {"visits", 412}, {"winrate", 0.875}}},
        {"turnNumber", 2},
    };
    const std::string with_list = with_empty_list.dump();
    with_empty_list.erase("moveInfos");
    for (const std::string& line : {with_list, with_empty_list.dump()}) {
        const auto package = Parse(line, black_);
        ASSERT_TRUE(package.has_value()) << Message(package);
        EXPECT_TRUE(package->result.move_infos.empty());
        EXPECT_EQ(package->result.root_visits, 412u);
        EXPECT_EQ(package->turn_number, 2);
        EXPECT_DOUBLE_EQ(package->result.root_winrate_defender, 0.875);
        EXPECT_DOUBLE_EQ(package->result.root_score_lead_defender, -0.75);
        ASSERT_TRUE(package->result.root_ownership_defender.has_value());
        EXPECT_FLOAT_EQ((*package->result.root_ownership_defender)[360], 0.125f);
    }
    const auto mirrored = Parse(with_empty_list.dump(), white_);
    ASSERT_TRUE(mirrored.has_value()) << Message(mirrored);
    EXPECT_DOUBLE_EQ(mirrored->result.root_winrate_defender, 0.125);
    EXPECT_DOUBLE_EQ(mirrored->result.root_score_lead_defender, 0.75);
}

TEST_F(ProtocolCodecTest, OwnershipIsOptional) {
    json package = FinalPackage();
    package.erase("ownership");
    package["moveInfos"][0].erase("ownership");
    const auto parsed = Parse(package.dump(), black_);
    ASSERT_TRUE(parsed.has_value()) << Message(parsed);
    EXPECT_FALSE(parsed->result.root_ownership_defender.has_value());
    ASSERT_EQ(parsed->result.move_infos.size(), 2u);
    EXPECT_FALSE(parsed->result.move_infos[0].ownership_defender.has_value());
    EXPECT_EQ(parsed->result.root_visits, 8u);
}

TEST_F(ProtocolCodecTest, NoResultsPackageCarriesNoNumbers) {
    // What a terminated query receives instead of an analysis (reportNoAnalysis).
    const auto package = Parse(R"({"id":"q-1","turnNumber":3,"isDuringSearch":false,"noResults":true})", black_);
    ASSERT_TRUE(package.has_value()) << Message(package);
    EXPECT_TRUE(package->result.no_results);
    EXPECT_FALSE(package->is_control_echo);
    EXPECT_FALSE(package->is_during_search);
    EXPECT_EQ(package->id, "q-1");
    EXPECT_EQ(package->turn_number, 3);
    EXPECT_EQ(package->result.root_visits, 0u);
    EXPECT_FALSE(package->result.root_ownership_defender.has_value());
    EXPECT_TRUE(package->result.move_infos.empty());
}

TEST_F(ProtocolCodecTest, RulesSubstitutionWarningIsInterceptedWithTheSubstitutedRules) {
    const std::string line = R"({"field":"rules","id":"q-1","warning":"Rules chinese-ogs not supported by neural net, using tromp-taylor instead"})";
    const auto package = Parse(line, black_);
    ASSERT_TRUE(Refused(package, EngineErrorCode::kRulesOverridden)) << Message(package);
    EXPECT_EQ(QueryId(package), std::optional<std::string>("q-1"));
    EXPECT_EQ(ActualRules(package), std::optional<std::string>("tromp-taylor"));
    EXPECT_NE(Message(package).find("not supported by neural net"), std::string::npos);
    // The interception does not depend on the wording carrying a parseable rule set.
    const auto unworded = Parse(R"({"field":"rules","id":"q-1","warning":"something else"})", black_);
    ASSERT_TRUE(Refused(unworded, EngineErrorCode::kRulesOverridden)) << Message(unworded);
    EXPECT_FALSE(ActualRules(unworded).has_value());
}

TEST_F(ProtocolCodecTest, EngineErrorsAndOtherWarningsAreProtocolErrors) {
    // v1.18.2 refuses a request without rules per id.
    const auto missing = Parse(R"({"error":"Must specify rules string, such as \"chinese\" or \"tromp-taylor\", or a JSON object with detailed rules parameters.","field":"rules","id":"q-1"})", black_);
    EXPECT_TRUE(Refused(missing, EngineErrorCode::kProtocolError)) << Message(missing);
    EXPECT_EQ(QueryId(missing), std::optional<std::string>("q-1"));
    EXPECT_NE(Message(missing).find("\"rules\""), std::string::npos) << Message(missing);
    EXPECT_FALSE(ActualRules(missing).has_value());
    // An unknown field warns and the search goes on: the request was not understood as written.
    const auto unknown = Parse(R"json({"field":"focusMoves","id":"q-1","warning":"Unexpected or unused field, do you have a typo? (set warnUnusedFields=false in the config to disable this warning)"})json", black_);
    EXPECT_TRUE(Refused(unknown, EngineErrorCode::kProtocolError)) << Message(unknown);
    EXPECT_EQ(QueryId(unknown), std::optional<std::string>("q-1"));
    EXPECT_NE(Message(unknown).find("focusMoves"), std::string::npos) << Message(unknown);
    // An error that names no id belongs to no query; the client settles it as a process-generation fault.
    const auto unowned = Parse(R"({"error":"Request must have a string \"id\" field"})", black_);
    EXPECT_TRUE(Refused(unowned, EngineErrorCode::kProtocolError)) << Message(unowned);
    EXPECT_FALSE(QueryId(unowned).has_value());
}

TEST_F(ProtocolCodecTest, ControlEchoesAreReceiptsOnly) {
    for (const std::string_view line : {
             R"({"action":"terminate","id":"ctl-7","terminateId":"q-1"})",
             R"({"action":"terminate_all","id":"ctl-8","turnNumbers":[1,2]})",
             R"({"action":"clear_cache","id":"ctl-9"})",
             R"({"action":"query_version","id":"ctl-4","version":"1.18.2","git_hash":"fd0723f"})",
         }) {
        const auto package = Parse(line, black_);
        ASSERT_TRUE(package.has_value()) << line << ": " << Message(package);
        EXPECT_TRUE(package->is_control_echo) << line;
        EXPECT_EQ(package->id.substr(0, 4), "ctl-") << line;
        EXPECT_FALSE(package->result.no_results) << line;
    }
}

TEST_F(ProtocolCodecTest, CrLfAndLfLinesParseAlike) {
    const std::string body = FinalPackage().dump();
    const std::string warning = R"({"field":"rules","id":"q-1","warning":"Rules chinese-ogs not supported by neural net, using tromp-taylor instead"})";
    for (const std::string_view ending : {std::string_view(), std::string_view("\n"), std::string_view("\r\n")}) {
        const std::string suffix(ending);
        const auto package = Parse(body + suffix, black_);
        ASSERT_TRUE(package.has_value()) << Message(package);
        EXPECT_EQ(package->result.root_visits, 8u);
        EXPECT_DOUBLE_EQ(package->result.root_winrate_defender, 0.75);
        const auto refused = Parse(warning + suffix, black_);
        ASSERT_TRUE(Refused(refused, EngineErrorCode::kRulesOverridden)) << Message(refused);
        EXPECT_EQ(ActualRules(refused), std::optional<std::string>("tromp-taylor"));
        std::vector<char> storage(body.size() + suffix.size() + simdjson::SIMDJSON_PADDING);
        std::copy(body.begin(), body.end(), storage.begin());
        std::copy(suffix.begin(), suffix.end(), storage.begin() + static_cast<std::ptrdiff_t>(body.size()));
        const auto padded = ParseKataGoLine(parser_, std::string_view(storage.data(), body.size() + suffix.size()),
                                            storage.size(), black_);
        ASSERT_TRUE(padded.has_value()) << Message(padded);
        EXPECT_EQ(padded->result.root_visits, 8u);
    }
    const auto leading = Parse(" \t" + body + "\r\n", black_);
    ASSERT_TRUE(leading.has_value()) << Message(leading);
    EXPECT_EQ(leading->result.root_visits, 8u);
}

TEST_F(ProtocolCodecTest, KeyOrderAndForeignKeysDoNotMatter) {
    // The parser walks each object once, so the engine may write its keys in any order and add new ones.
    const auto package = Parse(R"({"turnNumber":4,"ownership":)" + Tensor(0.75f, 0.25f).dump() + R"(,"policy":[0.5,0.5],
        "rootInfo":{"winrate":0.25,"unexpected":{"deep":[1,2,3]},"visits":99,"scoreLead":-4.5,"currentPlayer":"W"},
        "ownershipStdev":[0.1],"moveInfos":[{"winrate":0.5,"pv":["pass"],"move":"A1","visits":50,"scoreLead":1.5,
        "isSymmetryOf":"T19","order":0,"prior":0.5}],"isDuringSearch":true,"id":"q-1"})", black_);
    ASSERT_TRUE(package.has_value()) << Message(package);
    EXPECT_EQ(package->id, "q-1");
    EXPECT_EQ(package->turn_number, 4);
    EXPECT_TRUE(package->is_during_search);
    EXPECT_EQ(package->result.root_visits, 99u);
    EXPECT_DOUBLE_EQ(package->result.root_winrate_defender, 0.25);
    EXPECT_DOUBLE_EQ(package->result.root_score_lead_defender, -4.5);
    ASSERT_EQ(package->result.move_infos.size(), 1u);
    EXPECT_EQ(package->result.move_infos[0].move, Point(18, 0));  // A1
    EXPECT_EQ(package->result.move_infos[0].visits, 50u);
}

TEST_F(ProtocolCodecTest, OneParserHandlesEveryKindOfLineInAnyOrder) {
    // kind: 0 control echo, 1 rules warning, 2 analysis package, 3 noResults package, 4 error without id
    const std::vector<std::pair<std::string, int>> lines{
        {R"({"action":"terminate","id":"ctl-7","terminateId":"q-1"})", 0},
        {R"({"field":"rules","id":"q-1","warning":"Rules chinese-ogs not supported by neural net, using tromp-taylor instead"})", 1},
        {FinalPackage().dump(), 2},  // long: three 361-value tensors make the parser grow its buffers
        {R"({"id":"q-1","turnNumber":3,"isDuringSearch":false,"noResults":true})", 3},
        {R"({"error":"Request must have a string \"id\" field"})", 4},
        {R"({"id":"q-1","turnNumber":0,"isDuringSearch":false,"noResults":true})", 3},
    };
    // A raw string whose terminator is mistyped runs on to the next `)"` and swallows the entries after it.
    ASSERT_EQ(lines.size(), 6u);
    const auto expect = [this](const std::string& line, const int kind, const KataGoQuery& query) {
        const auto package = Parse(line, query);
        switch (kind) {
        case 0:
            ASSERT_TRUE(package.has_value()) << Message(package);
            ASSERT_TRUE(package->is_control_echo);
            break;
        case 1:
            ASSERT_TRUE(Refused(package, EngineErrorCode::kRulesOverridden)) << Message(package);
            break;
        case 2:
            ASSERT_TRUE(package.has_value()) << Message(package);
            ASSERT_EQ(package->result.root_visits, 8u);
            break;
        case 3:
            ASSERT_TRUE(package.has_value()) << Message(package);
            ASSERT_TRUE(package->result.no_results);
            break;
        default:
            ASSERT_TRUE(Refused(package, EngineErrorCode::kProtocolError)) << Message(package);
            break;
        }
    };
    for (const auto& [line, kind] : lines) {
        expect(line, kind, black_);
    }
    for (auto line = lines.rbegin(); line != lines.rend(); ++line) {
        expect(line->first, line->second, white_);
    }
    // The parser is still correct after all of that.
    const auto again = Parse(lines[2].first, white_);
    ASSERT_TRUE(again.has_value()) << Message(again);
    EXPECT_DOUBLE_EQ(again->result.root_winrate_defender, 0.25);
}

TEST_F(ProtocolCodecTest, PaddedBuffersAreParsedInPlace) {
    const simdjson::padded_string padded(FinalPackage().dump());
    auto package = ParseKataGoLine(parser_, std::string_view(padded.data(), padded.size()), padded.size() + simdjson::SIMDJSON_PADDING, black_);
    ASSERT_TRUE(package.has_value()) << Message(package);
    EXPECT_EQ(package->result.root_visits, 8u);
    // A padded buffer with a CRLF terminator.
    const std::string text = FinalPackage().dump() + "\r\n";
    std::vector<char> buffer(text.size() + simdjson::SIMDJSON_PADDING);
    std::copy(text.begin(), text.end(), buffer.begin());
    package = ParseKataGoLine(parser_, std::string_view(buffer.data(), text.size()), buffer.size(), white_);
    ASSERT_TRUE(package.has_value()) << Message(package);
    EXPECT_DOUBLE_EQ(package->result.root_winrate_defender, 0.25);
    // Storage that is promised but not there is refused, not read.
    const auto short_storage = ParseKataGoLine(parser_, std::string_view(buffer.data(), text.size()),
                                               buffer.size() - 1, white_);
    EXPECT_TRUE(Refused(short_storage, EngineErrorCode::kReadFailed)) << Message(short_storage);
}

TEST_F(ProtocolCodecTest, EscapedStringsAreUnescapedOnBothPaths) {
    KataGoQuery query = SampleQuery();
    query.query_id = "gen 2 \"副\"\\é";
    const std::string line = R"({"id":"gen 2 \"副\"\\é","turnNumber":0,"isDuringSearch":false,"noResults":true})";
    auto package = Parse(line, query);
    ASSERT_TRUE(package.has_value()) << Message(package);
    EXPECT_EQ(package->id, query.query_id);
    const simdjson::padded_string padded(line);
    package = ParseKataGoLine(parser_, std::string_view(padded.data(), padded.size()), padded.size() + simdjson::SIMDJSON_PADDING, query);
    ASSERT_TRUE(package.has_value()) << Message(package);
    EXPECT_EQ(package->id, query.query_id);
}

TEST_F(ProtocolCodecTest, PackagesOfAnotherQueryAreRefused) {
    const auto package = Parse(FinalPackage("q-2").dump(), black_);
    EXPECT_TRUE(Refused(package, EngineErrorCode::kProtocolError)) << Message(package);
    EXPECT_EQ(QueryId(package), std::optional<std::string>("q-2"));
    EXPECT_NE(Message(package).find("\"q-2\""), std::string::npos) << Message(package);
    EXPECT_NE(Message(package).find("\"q-1\""), std::string::npos) << Message(package);
}

TEST_F(ProtocolCodecTest, APackageBindsTheQueryItsIdNames) {
    // A client that keeps a table of pending requests finds the query by the id the line carries.
    struct Table {
        std::map<std::string, const KataGoQuery*> pending;
        std::vector<std::string> asked_for;
    } table{{{"q-black", &black_}, {"q-white", &white_}}, {}};
    const auto find = [](void* context, const std::string_view id) -> const KataGoQuery* {
        Table& table = *static_cast<Table*>(context);
        table.asked_for.emplace_back(id);
        const auto found = table.pending.find(std::string(id));
        return found == table.pending.end() ? nullptr : found->second;
    };
    const auto parse = [&](const std::string& text, Table& context) {
        std::string padded(text);
        padded.resize(text.size() + simdjson::SIMDJSON_PADDING, '\0');
        return ParseKataGoLine(parser_, std::string_view(padded.data(), text.size()), padded.size(), &context, find);
    };
    const auto black = parse(FinalPackage("q-black").dump(), table);
    ASSERT_TRUE(black.has_value()) << Message(black);
    EXPECT_EQ(black->id, "q-black");
    EXPECT_DOUBLE_EQ(black->result.root_winrate_defender, 0.75);
    EXPECT_DOUBLE_EQ(black->result.root_score_lead_defender, 2.25);
    const auto white = parse(FinalPackage("q-white").dump(), table);
    ASSERT_TRUE(white.has_value()) << Message(white);
    EXPECT_DOUBLE_EQ(white->result.root_winrate_defender, 0.25);  // the named query's defender is White
    EXPECT_DOUBLE_EQ(white->result.root_score_lead_defender, -2.25);
    ASSERT_TRUE(white->result.root_ownership_defender.has_value());
    EXPECT_FLOAT_EQ((*white->result.root_ownership_defender)[0], -0.25f);
    EXPECT_EQ(table.asked_for, (std::vector<std::string>{"q-black", "q-white"}));
    const auto unknown = parse(FinalPackage("q-9").dump(), table);
    EXPECT_TRUE(Refused(unknown, EngineErrorCode::kProtocolError)) << Message(unknown);
    EXPECT_EQ(QueryId(unknown), std::optional<std::string>("q-9"));
    const auto no_results = parse(R"({"id":"q-white","turnNumber":1,"isDuringSearch":false,"noResults":true})", table);
    ASSERT_TRUE(no_results.has_value()) << Message(no_results);
    EXPECT_TRUE(no_results->result.no_results);
    table.asked_for.clear();
    // Errors, warnings and echoes never need the query.
    const auto error = parse(R"({"id":"q-9","field":"komi","error":"Must be a integer or half-integer"})", table);
    EXPECT_TRUE(Refused(error, EngineErrorCode::kProtocolError)) << Message(error);
    EXPECT_EQ(QueryId(error), std::optional<std::string>("q-9"));
    const auto rules = parse(R"({"field":"rules","id":"q-9","warning":"Rules chinese-ogs not supported by neural net, using tromp-taylor instead"})", table);
    EXPECT_TRUE(Refused(rules, EngineErrorCode::kRulesOverridden)) << Message(rules);
    EXPECT_EQ(ActualRules(rules), std::optional<std::string>("tromp-taylor"));
    const auto unowned = parse(R"({"error":"internal failure"})", table);
    EXPECT_TRUE(Refused(unowned, EngineErrorCode::kProtocolError)) << Message(unowned);
    EXPECT_FALSE(QueryId(unowned).has_value());
    const auto echo = parse(R"({"action":"terminate","id":"ctl-7","terminateId":"q-black"})", table);
    ASSERT_TRUE(echo.has_value()) << Message(echo);
    EXPECT_TRUE(echo->is_control_echo);
    EXPECT_TRUE(table.asked_for.empty());
}

TEST_F(ProtocolCodecTest, RejectsIncompleteAndOutOfRangeAnalysis) {
    for (const char* field : {"turnNumber", "isDuringSearch"}) {
        auto packet = FinalPackage();
        packet.erase(field);
        EXPECT_FALSE(Parse(packet.dump(), black_).has_value()) << field;
    }
    auto packet = FinalPackage();
    packet["ownership"][0] = 1e39;
    EXPECT_FALSE(Parse(packet.dump(), black_).has_value());
    packet = FinalPackage();
    packet["moveInfos"][0]["winrate"] = -0.01;
    EXPECT_FALSE(Parse(packet.dump(), black_).has_value());
}

TEST_F(ProtocolCodecTest, MalformedLinesAreReadFailures) {
    json too_short = FinalPackage();
    too_short["ownership"].erase(360);
    json too_long = FinalPackage();
    too_long["ownership"].push_back(0.5);
    json without_winrate = FinalPackage();
    without_winrate["rootInfo"].erase("winrate");
    json negative_visits = FinalPackage();
    negative_visits["moveInfos"][0]["visits"] = -7;
    json unknown_move = FinalPackage();
    unknown_move["moveInfos"][1]["move"] = "Z9";
    json broken_pv = FinalPackage();
    broken_pv["moveInfos"][0]["pv"] = json::array({"C17", "I19"});
    json wrong_type = FinalPackage();
    wrong_type["rootInfo"]["scoreLead"] = "2.25";
    json without_root = FinalPackage();
    without_root.erase("rootInfo");
    json numbers_as_visits = FinalPackage();
    numbers_as_visits["rootInfo"]["visits"] = 8.5;
    const std::vector<std::string> lines{
        "", "   ", "{", "[1,2]", "\"text\"", R"({"turnNumber":1,"isDuringSearch":false})", "not json",
        too_short.dump(), too_long.dump(), without_winrate.dump(), negative_visits.dump(), unknown_move.dump(),
        broken_pv.dump(), wrong_type.dump(), without_root.dump(), numbers_as_visits.dump(),
        FinalPackage().dump().substr(0, 40),
    };
    for (const std::string& line : lines) {
        const auto package = Parse(line, black_);
        EXPECT_TRUE(Refused(package, EngineErrorCode::kReadFailed)) << line.substr(0, 60) << ": " << Message(package);
        EXPECT_FALSE(Message(package).empty()) << line.substr(0, 60);
        EXPECT_FALSE(QueryId(package).has_value());
    }
}

TEST_F(ProtocolCodecTest, ARecordedEnginePackageParses) {
    // Written by the CUDA build of v1.18.2 on 2026-12-04 for an empty-board query (arrays shortened).
    const std::string line = R"({"id":"q_rules","isDuringSearch":false,"moveInfos":[{"edgeVisits":7,"edgeWeight":43.3837845,"lcb":0.29045501,"move":"pass","order":0,"playSelectionValue":43.3837845,"prior":7.01575118e-05,"pv":["pass","pass","pass"],"scoreLead":-0.0194630356,"scoreMean":-0.0194630356,"scoreSelfplay":-0.0300914862,"scoreStdev":5.18843043,"utility":-0.0926207147,"utilityLcb":-0.675495981,"visits":7,"weight":43.3837845,"winrate":0.498624748}],"rootInfo":{"currentPlayer":"B","rawLead":6.06651306,"rawNoResultProb":0.0,"rawScoreSelfplay":9.37933826,"rawScoreSelfplayStdev":15.9444502,"rawStScoreError":1.60254753,"rawStWrError":0.049604699,"rawVarTimeLeft":20.5542221,"rawWinrate":0.928658068,"scoreLead":0.199913337,"scoreSelfplay":0.309082795,"scoreStdev":6.17978285,"symHash":"47E1EBDAE69A5DED3FF8DB1FA4E91845","thisHash":"47E1EBDAE69A5DED3FF8DB1FA4E91845","utility":-0.0573265397,"visits":8,"weight":45.00608325574784,"winrate":0.514125819},"turnNumber":0})";
    // The engine echoes the request id, so the queries must carry the recorded one.
    KataGoQuery black_query = SampleQuery();
    black_query.query_id = "q_rules";
    KataGoQuery white_query = SampleQuery(Color::kWhite);
    white_query.query_id = "q_rules";
    const auto black = Parse(line, black_query);
    ASSERT_TRUE(black.has_value()) << Message(black);
    EXPECT_EQ(black->turn_number, 0);
    EXPECT_EQ(black->result.root_visits, 8u);
    EXPECT_DOUBLE_EQ(black->result.root_winrate_defender, 0.514125819);
    EXPECT_DOUBLE_EQ(black->result.root_score_lead_defender, 0.199913337);
    EXPECT_FALSE(black->result.root_ownership_defender.has_value());  // the recorded query asked for none
    ASSERT_EQ(black->result.move_infos.size(), 1u);
    EXPECT_TRUE(black->result.move_infos[0].move.is_pass());
    EXPECT_EQ(black->result.move_infos[0].visits, 7u);
    EXPECT_DOUBLE_EQ(black->result.move_infos[0].policy_prior, 7.01575118e-05);
    EXPECT_EQ(black->result.move_infos[0].pv, (std::vector<MoveOrPass>(3, MoveOrPass::pass())));
    const auto white = Parse(line, white_query);
    ASSERT_TRUE(white.has_value()) << Message(white);
    EXPECT_DOUBLE_EQ(white->result.root_winrate_defender, 1.0 - 0.514125819);
    EXPECT_DOUBLE_EQ(white->result.root_score_lead_defender, -0.199913337);
}

} // namespace
