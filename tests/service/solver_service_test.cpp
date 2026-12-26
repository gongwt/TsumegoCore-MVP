// T5.1: the service under tsumego-eval, in process.
//
// ProblemImportTest reads problem records: every field of one record reaches the TsumegoProblem, a record
// both languages pinned gives the input hash both pinned, and each line that cannot stand for one problem
// is refused naming its field.
//
// EvalSummaryTest prints the summary line: the design document's example, byte for byte, and the names of
// every enumerator the schema lists.
//
// SolverServiceTest runs the real KataGoFramedSolver on a scripted engine through TsumegoSolverService:
// a solve that needs no query, a solve ended by the caller, the latencies of a query cancelled by the caller
// and of one ended by the deadline, the guard that stops a solve past its deadline and lets the caller go
// when it still does not return, several callers at once, and the progress sink's lifetime.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <boost/asio.hpp>
#include <nlohmann/json.hpp>

#include "framing/tsumego_framer.hpp"
#include "service/solver_service.hpp"
#include "topology/benson.hpp"

namespace {

namespace net = boost::asio;
using json = nlohmann::json;
using namespace tsumego::v1;
using Clock = std::chrono::steady_clock;

constexpr std::string_view kTwoEyesSgf =
    "(;FF[4]GM[1]SZ[19]PL[B]AB[aa][ba][ca][da][ea][ab][cb][eb][ac][bc][cc][dc][ec])";

// The design document's example record and its summary, byte for byte.
constexpr std::string_view kTwoEyesRecord =
    R"JSON({"problem_id":"corner-two-eyes","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[aa][ba][ca][da][ea][ab][cb][eb][ac][bc][cc][dc][ec])","target_coord":"cb","polarity":"kLive","history_origin":"kSetupPosition"})JSON";
constexpr std::string_view kTwoEyesSummary =
    R"JSON({"problem_id":"corner-two-eyes","best_status":"kUnconditionalAlive","evidence_level":"kRuleProven","best_moves":[],"goal_proving_move":null,"status_goal_achieved":false,"tiebreak_optimization_completed":false,"all_candidates_evaluated":false,"root_optimality_confirmed":false,"history_assumption":"kFreshSetup","stop_reason":"kRuleTerminated"})JSON";

std::string Text(const std::string_view text) {
    return std::string(text);
}

// The field a refused line is refused on; empty when the line was read as a problem.
std::string FieldOf(const std::string& line) {
    const Expected<ImportedProblem, ProblemImportError> imported = ImportProblemJsonLine(line);
    if (imported) {
        return {};
    }
    return imported.error().field;
}

std::string ReasonOf(const std::string& line) {
    const Expected<ImportedProblem, ProblemImportError> imported = ImportProblemJsonLine(line);
    return imported ? std::string("the line was read as a problem") : imported.error().reason;
}

ImportedProblem Import(const std::string_view line, const SolverConfig& frozen = SolverConfig{}) {
    const Expected<ImportedProblem, ProblemImportError> imported = ImportProblemJsonLine(line, frozen);
    if (!imported) {
        ADD_FAILURE() << "the record was refused: " << imported.error().field << ": " << imported.error().reason;
        return ImportedProblem{};
    }
    return std::move(*imported);
}

// A record of the table, with `@` standing in for a well-formed board.
std::string Filled(const std::string_view pattern) {
    std::string line(pattern);
    const std::string board = Text(kTwoEyesSgf);
    for (std::size_t at = line.find('@'); at != std::string::npos; at = line.find('@', at + board.size())) {
        line.replace(at, 1U, board);
    }
    return line;
}

bool Has(const BitMask361& stones, const std::string_view coord) {
    return stones.test(MoveOrPass::from_coord(Coord{static_cast<std::uint8_t>(coord[1] - 'a'),
                                                     static_cast<std::uint8_t>(coord[0] - 'a')})
                           .index);
}

// The design document's summary as the report behind it: a root board that settled by rule, with nothing
// recommended. (That the solver answers exactly this for the example is SolverServiceTest's to show.)
SolveReport DesignReport() {
    SolveReport report;
    report.best_status = LifeStatus::kUnconditionalAlive;
    report.evidence_level = EvidenceLevel::kRuleProven;
    report.stop_reason = StopReason::kRuleTerminated;
    return report;
}

// ---- a scripted engine -------------------------------------------------------------------------------------

// Holds every query until it is stopped, then answers the way the real client answers a stopped request
// that was in the engine: no result yet, was_cancelled, and the two latencies of that request. An engine
// may also answer without them (a request that was stopped while it was still queued), or may ignore the
// stop and hold the query until the test lets it go.
class HoldingEngine final : public IKataGoClient {
public:
    enum class Answer {
        kWithLatencies,
        kWithoutLatencies,
        kNever,
    };

    explicit HoldingEngine(const Answer answer) noexcept : answer_(answer) {}

    net::awaitable<Expected<KataGoResult, EngineError>> async_analyze(const KataGoQuery& /*query*/,
                                                                     std::stop_token stop) override {
        ++asked;
        net::steady_timer timer(co_await net::this_coro::executor);
        while (!stop.stop_requested()) {
            co_await Pause(timer);
        }
        ++stopped;
        if (answer_ == Answer::kNever) {
            while (!released.load(std::memory_order_acquire)) {
                co_await Pause(timer);
            }
        }
        KataGoResult result;
        result.no_results = true;
        result.was_cancelled = true;
        if (answer_ == Answer::kWithLatencies) {
            result.cancel_timing = KataGoCancelTiming{1.5, 2.5};
        }
        ++returned;
        co_return result;
    }

    void Release() noexcept { released.store(true, std::memory_order_release); }

    const Answer answer_;
    std::atomic<int> asked{0};     // queries the engine was asked
    std::atomic<int> stopped{0};   // of those: the ones whose stop was seen
    std::atomic<int> returned{0};  // of those: the ones answered

private:
    static net::awaitable<void> Pause(net::steady_timer& timer) {
        timer.expires_after(std::chrono::milliseconds(2));
        co_await timer.async_wait(net::use_awaitable);
    }

    std::atomic<bool> released{false};
};

// An enclosed black corner group with one liberty: nothing settles it at the root, so it reaches the engine.
TsumegoProblem EnclosedCorner() {
    return Import(R"JSON({"problem_id":"enclosed","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])","history_origin":"kSetupPosition","target_coord":"ba","polarity":"kLive","survival_semantics":"kKeepOriginalChain"})JSON")
        .problem;
}

// The service around an engine the test goes on holding itself.
std::unique_ptr<TsumegoSolverService> ServiceWith(HoldingEngine& engine, const SolverServiceOptions& options = {}) {
    auto made = TsumegoSolverService::Create(
        std::shared_ptr<IKataGoClient>(&engine, [](IKataGoClient*) {}), SolverServiceConfig{}, options);
    if (!made) {
        ADD_FAILURE() << "the service was not created: " << made.error().message;
        return nullptr;
    }
    return std::move(*made);
}

// Counts the solver's events; it must be told the end of the solve exactly once.
class CountingSink final : public ISolveProgressSink {
public:
    void on_progress(const SolveProgressEvent& event) noexcept override {
        ++events;
        if (event.stage == SolveStage::kCompleted) {
            ++completed;
        }
    }

    std::atomic<int> events{0};
    std::atomic<int> completed{0};
};

json TraceOf(const TsumegoProblem& problem, const SolveWithExportResult& solved, const std::string_view id,
             const std::string_view manifestSha) {
    const Expected<std::string, ErrorDetail> text =
        SerializeTrajectoryRecordJson(problem, solved, std::string(id), std::string(manifestSha));
    if (!text) {
        ADD_FAILURE() << "the trajectory was not exported: " << text.error().field << ": " << text.error().reason;
        return json::object();
    }
    return json::parse(*text);
}

} // namespace

// ---- reading a problem record -------------------------------------------------------------------------------

TEST(ProblemImportTest, EveryFieldOfARecordReachesTheProblem) {
    const ImportedProblem imported = Import(Filled(
        R"JSON({"problem_id":"every-field","sgf":"(;FF[4]GM[1]SZ[19]CA[UTF-8]PL[W]C[两个眼]AB[aa][ba]AW[ss])",)JSON"
        R"JSON("history_origin":"kGameHistory","history_base_board":"(;FF[4]GM[1]SZ[19]PL[W]AB[aa])",)JSON"
        R"JSON("pre_moves":[["W","ss"],["B","ba"]],"target_coord":"ba","target_zone":["ba","aa","ab"],"polarity":"kKill",)JSON"
        R"JSON("objective_mode":"kFindSatisfyingMove","acceptable_statuses":["kDead","kDefenderUnfavorableKo"],)JSON"
        R"JSON("survival_semantics":"kKeepOriginalChain","preference_order":"kSekiOverKo","optimize_sente_and_score":false,)JSON"
        R"JSON("budget":{"total_query_budget":64,"max_focus_queries":0,"max_tier2_queries":1,"max_fallback_queries":2,"min_candidate_visits":100000,"tier2_max_plies":256,"timeout_ms":3600000},)JSON"
        R"JSON("purpose":"unit","expected":{"framing_supported":false,"framing_error":"kRoiTooLarge","invariant":"walls_benson_alive","check":"support_scope","expected_best_status":"kDead","expected_stop_reason":"kFramingUnsupported","accepted_first_moves":["ss"],"notes":""}})JSON"));
    const TsumegoProblem& problem = imported.problem;

    EXPECT_EQ(imported.problem_id, "every-field");
    EXPECT_EQ(problem.to_play, Color::kWhite);
    EXPECT_TRUE(Has(problem.initial_board.black_stones, "aa"));
    EXPECT_TRUE(Has(problem.initial_board.black_stones, "ba"));
    EXPECT_TRUE(Has(problem.initial_board.white_stones, "ss"));
    EXPECT_FALSE(Has(problem.initial_board.black_stones, "bb"));
    EXPECT_NE(problem.initial_board.position_hash, std::uint64_t{0});
    EXPECT_EQ(problem.history_origin, HistoryOrigin::kGameHistory);
    ASSERT_TRUE(problem.history_base_board.has_value());
    EXPECT_EQ(problem.history_base_board->black_stones.count(), 1U);
    ASSERT_EQ(problem.pre_moves.size(), 2U);
    EXPECT_EQ(problem.pre_moves[0].color, Color::kWhite);
    EXPECT_EQ(problem.pre_moves[1].color, Color::kBlack);
    EXPECT_EQ(problem.pre_moves[0].move, MoveOrPass::from_coord(Coord{18, 18}));
    ASSERT_TRUE(problem.target_coord.has_value());
    EXPECT_EQ(*problem.target_coord, (Coord{0, 1}));
    ASSERT_TRUE(problem.target_zone.has_value());
    EXPECT_EQ(problem.target_zone->count(), 3U);
    EXPECT_EQ(problem.polarity, ProblemPolarity::kKill);
    EXPECT_EQ(problem.objective_mode, QueryObjectiveMode::kFindSatisfyingMove);
    EXPECT_EQ(problem.acceptable_statuses, ToStatusBit(LifeStatus::kDead) | ToStatusBit(LifeStatus::kDefenderUnfavorableKo));
    EXPECT_EQ(problem.survival_semantics, SurvivalSemantics::kKeepOriginalChain);
    EXPECT_EQ(problem.preference_order, LifePreferenceOrder::kSekiOverKo);
    EXPECT_FALSE(problem.optimize_sente_and_score);
    EXPECT_FALSE(problem.initial_ko_point.has_value());
    EXPECT_EQ(problem.budget.total_query_budget, 64U);
    EXPECT_EQ(problem.budget.max_focus_queries, 0U);
    EXPECT_EQ(problem.budget.max_tier2_queries, 1U);
    EXPECT_EQ(problem.budget.max_fallback_queries, 2U);
    EXPECT_EQ(problem.budget.min_candidate_visits, 100000U);
    EXPECT_EQ(problem.budget.tier2_max_plies, 256U);
    EXPECT_EQ(problem.budget.timeout_ms, 3600000U);
}

TEST(ProblemImportTest, AKoOnlyRecordKeepsItsPointAndASetupRecordKeepsNoHistory) {
    const ImportedProblem ko = Import(Filled(
        R"JSON({"problem_id":"ko","sgf":"@","target_coord":"cb","history_origin":"kKoOnlyWithoutHistory","initial_ko_point":"ss"})JSON"));
    ASSERT_TRUE(ko.problem.initial_ko_point.has_value());
    EXPECT_EQ(*ko.problem.initial_ko_point, (Coord{18, 18}));
    EXPECT_FALSE(ko.problem.history_base_board.has_value());
    EXPECT_TRUE(ko.problem.pre_moves.empty());
    EXPECT_EQ(ko.problem.polarity, ProblemPolarity::kAuto);
    EXPECT_EQ(ko.problem.objective_mode, QueryObjectiveMode::kFindBestStatus);
    EXPECT_EQ(ko.problem.acceptable_statuses, 0U);
    EXPECT_EQ(ko.problem.survival_semantics, SurvivalSemantics::kLiveInZone);
    EXPECT_EQ(ko.problem.preference_order, LifePreferenceOrder::kFavorableKoOverSeki);
    EXPECT_TRUE(ko.problem.optimize_sente_and_score);
    EXPECT_FALSE(ko.problem.target_zone.has_value());
    // An omitted base board is the empty board with Black to play first.
    const ImportedProblem fromEmpty = Import(Filled(
        R"JSON({"problem_id":"from-empty","sgf":"(;FF[4]GM[1]SZ[19]PL[W]AB[ba]AW[ss])","history_origin":"kGameHistory","pre_moves":[["B","ba"],["W","ss"]]})JSON"));
    ASSERT_TRUE(fromEmpty.problem.history_base_board.has_value());
    EXPECT_EQ(fromEmpty.problem.history_base_board->black_stones.count(), 0U);
}

TEST(ProblemImportTest, BothLanguagesPinTheSameInputHash) {
    // The vector of tests/solver/ranker_s1_s9_test.cpp and bench/scripts/tests/test_trace_contract.py,
    // as a record.
    const ImportedProblem imported = Import(
        R"JSON({"problem_id":"pinned","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[bb][cb][bc][db]AW[cc])","history_origin":"kGameHistory",)JSON"
        R"JSON("history_base_board":"(;FF[4]GM[1]SZ[19]PL[B]AB[bb][cb][bc])","pre_moves":[["B","db"],["W","cc"]],)JSON"
        R"JSON("target_coord":"bb","target_zone":["bb","cb","bc","db","ab","ca","dc","bd"],"polarity":"kLive",)JSON"
        R"JSON("survival_semantics":"kKeepOriginalChain"})JSON");
    const auto sha = ComputeProblemInputSha256(imported.problem);
    ASSERT_TRUE(sha.has_value()) << sha.error().reason;
    EXPECT_EQ(*sha, "c4b0c29f0816d54dc460192dc57c13abf799fbe6ffa3b74c3f629e0e883f6512");
}

TEST(ProblemImportTest, AnOmittedFieldTakesTheFrozenDefaultAndAStatedOneReplacesIt) {
    SolverConfig frozen;
    frozen.default_budget.total_query_budget = 64;
    frozen.default_budget.min_candidate_visits = 100;
    frozen.default_budget.timeout_ms = 9000;
    const ImportedProblem omitted = Import(kTwoEyesRecord, frozen);
    EXPECT_EQ(omitted.problem.budget.total_query_budget, 64U);
    EXPECT_EQ(omitted.problem.budget.min_candidate_visits, 100U);
    EXPECT_EQ(omitted.problem.budget.max_tier2_queries, 20U);  // the SolverConfig default
    const ImportedProblem stated = Import(R"JSON({"problem_id":"a","sgf":")JSON" + Text(kTwoEyesSgf) +
                                              R"JSON(","history_origin":"kSetupPosition","budget":{"total_query_budget":1}})JSON",
                                          frozen);
    EXPECT_EQ(stated.problem.budget.total_query_budget, 1U);
    EXPECT_EQ(stated.problem.budget.min_candidate_visits, 100U);
    EXPECT_EQ(stated.problem.budget.timeout_ms, 9000U);
    // Without a frozen config the QueryBudgetConfig defaults stand.
    EXPECT_EQ(Import(kTwoEyesRecord).problem.budget.total_query_budget, 32U);
}

TEST(ProblemImportTest, ALoneBreakIsNoLineAndSpacesAroundARecordAreNothing) {
    // The CLI hands over the line without its break: CRLF and LF read alike, and so does a last line
    // without one. What is left of the text is the record's business.
    const ImportedProblem padded = Import("  " + Text(kTwoEyesRecord) + "\t ");
    EXPECT_EQ(padded.problem_id, "corner-two-eyes");
}

TEST(ProblemImportTest, ContentTheSolverReportsIsRead) {
    // Each of these is one problem: the solver's stop reason says what is wrong with it.
    const std::vector<std::string> records = {
        Filled(R"JSON({"problem_id":"ko-on-stone","sgf":"@","target_coord":"cb","history_origin":"kKoOnlyWithoutHistory","initial_ko_point":"cb"})JSON"),
        Filled(R"JSON({"problem_id":"ko-only","sgf":"@","target_coord":"cb","history_origin":"kKoOnlyWithoutHistory","initial_ko_point":"ss"})JSON"),
        Filled(R"JSON({"problem_id":"target-empty","sgf":"@","target_coord":"ss","history_origin":"kSetupPosition"})JSON"),
        Filled(R"JSON({"problem_id":"history-mismatch","sgf":"@","target_coord":"cb","history_origin":"kGameHistory","pre_moves":[["B","ss"],["W","pass"]]})JSON"),
        Filled(R"JSON({"problem_id":"not-alternating","sgf":"@","target_coord":"cb","history_origin":"kGameHistory","pre_moves":[["B","ss"],["B","pass"]]})JSON"),
        Filled(R"JSON({"problem_id":"side-to-play-mismatch","sgf":"@","target_coord":"cb","history_origin":"kGameHistory","pre_moves":[["B","pass"]]})JSON"),
        Filled(R"JSON({"problem_id":"auto","sgf":"@","history_origin":"kSetupPosition","polarity":"kAuto"})JSON"),
    };
    for (const std::string& record : records) {
        SCOPED_TRACE(record.substr(0U, 40U));
        EXPECT_EQ(FieldOf(record), std::string()) << ReasonOf(record);
    }
}

TEST(ProblemImportTest, ALineThatCannotStandForOneProblemIsRefusedNamingItsField) {
    struct Bad {
        std::string name;
        std::string line;
        std::string field;
    };
    const std::string good = Text(kTwoEyesRecord);
    std::vector<Bad> bad = {
        {"blank", "", "line"},
        {"spaces only", " \t\r\n", "line"},
        {"byte-order mark", std::string("\xEF\xBB\xBF") + good, "line"},
        // The JSON reader would stop at the NUL and take the record for whole. (A literal with a NUL in it
        // is a `std::string` of its whole length: from a bare pointer it would end at the NUL.)
        {"a NUL byte and more after the record", good + std::string("\0bogus", 6U), "line"},
        {"a NUL byte after a blank", good + std::string(" \0", 2U), "line"},
        {"a NUL byte inside the record",
         R"JSON({"problem_id": "a)JSON" + std::string("\0", 1U) + R"JSON(b", "sgf": "x", "history_origin": "kSetupPosition"})JSON", "line"},
        {"not JSON", "{\"problem_id\": \"a\"", "line"},
        {"not an object", "[1, 2]", "line"},
        {"NaN", "{\"problem_id\": \"a\", \"budget\": {\"timeout_ms\": NaN}}", "line"},
        {"a number beyond every double", "{\"problem_id\": 1e999}", "line"},
        {"invalid UTF-8", "{\"problem_id\": \"a\xFF\", \"sgf\": \"x\", \"history_origin\": \"kSetupPosition\"}", "line"},
        {"a key twice", "{\"problem_id\": \"a\", \"problem_id\": \"b\", \"sgf\": \"x\", \"history_origin\": \"kSetupPosition\"}", "problem_id"},
        {"a field the schema does not know", "{\"problem_id\": \"a\", \"extra\": 1}", "extra"},
        {"no problem_id", "{\"sgf\": \"x\", \"history_origin\": \"kSetupPosition\"}", "problem_id"},
        {"no sgf", "{\"problem_id\": \"a\", \"history_origin\": \"kSetupPosition\"}", "sgf"},
        {"no history_origin", "{\"problem_id\": \"a\", \"sgf\": \"x\"}", "history_origin"},
        {"empty problem_id", "{\"problem_id\": \"\", \"sgf\": \"x\", \"history_origin\": \"kSetupPosition\"}", "problem_id"},
        {"problem_id with a space", "{\"problem_id\": \"a b\", \"sgf\": \"x\", \"history_origin\": \"kSetupPosition\"}", "problem_id"},
        {"problem_id is not a string", "{\"problem_id\": 7, \"sgf\": \"x\", \"history_origin\": \"kSetupPosition\"}", "problem_id"},
        {"empty sgf", "{\"problem_id\": \"a\", \"sgf\": \"\", \"history_origin\": \"kSetupPosition\"}", "sgf"},
        {"an unknown history origin", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kGame"})JSON", "history_origin"},
        {"pre_moves without a game history", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","pre_moves":[["B","ss"]]})JSON", "pre_moves"},
        {"a game history without pre_moves", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kGameHistory"})JSON", "pre_moves"},
        {"pre_moves that are not pairs", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kGameHistory","pre_moves":[["B"]]})JSON", "pre_moves"},
        {"pre_moves of another colour", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kGameHistory","pre_moves":[["b","ss"]]})JSON", "pre_moves"},
        {"a move off the board", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kGameHistory","pre_moves":[["B","zz"]]})JSON", "pre_moves"},
        {"a ko point with a setup position", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","initial_ko_point":"ss"})JSON", "initial_ko_point"},
        {"a ko point that is no coordinate", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kKoOnlyWithoutHistory","initial_ko_point":"zz"})JSON", "initial_ko_point"},
        {"a coordinate of three letters", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","target_coord":"abc"})JSON", "target_coord"},
        {"a coordinate in capitals", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","target_coord":"CB"})JSON", "target_coord"},
        {"an empty target zone", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","target_zone":[]})JSON", "target_zone"},
        {"a target zone with a coordinate twice", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","target_zone":["aa","aa"]})JSON", "target_zone"},
        {"an unknown polarity", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","polarity":"kSeki"})JSON", "polarity"},
        {"an unknown objective mode", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","objective_mode":"kFindPass"})JSON", "objective_mode"},
        {"statuses without the satisfying mode", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","acceptable_statuses":["kDead"]})JSON", "acceptable_statuses"},
        {"the satisfying mode without statuses", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","objective_mode":"kFindSatisfyingMove"})JSON", "acceptable_statuses"},
        {"kUnknown among the statuses", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","objective_mode":"kFindSatisfyingMove","acceptable_statuses":["kUnknown"]})JSON", "acceptable_statuses"},
        {"a status twice", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","objective_mode":"kFindSatisfyingMove","acceptable_statuses":["kDead","kDead"]})JSON", "acceptable_statuses"},
        {"six statuses", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","objective_mode":"kFindSatisfyingMove","acceptable_statuses":["kDead","kDefenderUnfavorableKo","kSeki","kDefenderFavorableKo","kUnconditionalAlive","kDead"]})JSON", "acceptable_statuses"},
        {"an unknown survival semantics", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","survival_semantics":"kLiveEverywhere"})JSON", "survival_semantics"},
        {"an unknown preference order", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","preference_order":"kDeadOverKo"})JSON", "preference_order"},
        {"a flag that is not one", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","optimize_sente_and_score":"no"})JSON", "optimize_sente_and_score"},
        {"an empty budget", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","budget":{}})JSON", "budget"},
        {"a budget that is not an object", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","budget":32})JSON", "budget"},
        {"a budget field the schema does not know", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","budget":{"visits":32}})JSON", "visits"},
        {"no queries at all", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","budget":{"total_query_budget":0}})JSON", "budget.total_query_budget"},
        {"65 queries", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","budget":{"total_query_budget":65}})JSON", "budget.total_query_budget"},
        {"a negative budget", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","budget":{"max_focus_queries":-1}})JSON", "budget.max_focus_queries"},
        {"a budget written with a fraction", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","budget":{"total_query_budget":32.0}})JSON", "budget.total_query_budget"},
        {"a budget written with an exponent", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","budget":{"total_query_budget":3.2e1}})JSON", "budget.total_query_budget"},
        {"a boolean for a budget", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","budget":{"total_query_budget":true}})JSON", "budget.total_query_budget"},
        {"no timeout", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","budget":{"timeout_ms":0}})JSON", "budget.timeout_ms"},
        {"a timeout beyond the hour", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","budget":{"timeout_ms":3600001}})JSON", "budget.timeout_ms"},
        {"257 plies", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","budget":{"tier2_max_plies":257}})JSON", "budget.tier2_max_plies"},
        {"no minimum visits", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","budget":{"min_candidate_visits":0}})JSON", "budget.min_candidate_visits"},
        {"a purpose without expected", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","purpose":"unit"})JSON", "purpose"},
        {"expected without a purpose", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","expected":{"framing_supported":true}})JSON", "expected"},
        {"expected that is not an object", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","purpose":"u","expected":true})JSON", "expected"},
        {"expected without framing_supported", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","purpose":"u","expected":{}})JSON", "expected.framing_supported"},
        {"a negative case without its framing error", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","purpose":"u","expected":{"framing_supported":false}})JSON", "expected.framing_error"},
        {"an unknown framing error", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","purpose":"u","expected":{"framing_supported":false,"framing_error":"kNoFrame"}})JSON", "expected.framing_error"},
        {"an unknown check", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","purpose":"u","expected":{"framing_supported":true,"check":"all"}})JSON", "expected.check"},
        {"an invariant that is no enum", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","purpose":"u","expected":{"framing_supported":true,"invariant":"none"}})JSON", "expected.invariant"},
        {"an expected stop reason that is no enum", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","purpose":"u","expected":{"framing_supported":true,"expected_stop_reason":"kCancelled"}})JSON", "expected.expected_stop_reason"},
        {"notes that are too long", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","purpose":"u","expected":{"framing_supported":true,"notes":")JSON" + std::string(2049, 'n') + R"JSON("}})JSON", "expected.notes"},
        // The SGF itself.
        {"sgf that is not a game tree", R"JSON({"problem_id":"a","sgf":"not an sgf","history_origin":"kSetupPosition"})JSON", "sgf"},
        {"sgf without its closing bracket", R"JSON({"problem_id":"a","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[aa]","history_origin":"kSetupPosition"})JSON", "sgf"},
        {"two game trees", R"JSON({"problem_id":"a","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[aa])(;FF[4]GM[1]SZ[19]PL[B]AB[ba])","history_origin":"kSetupPosition"})JSON", "sgf"},
        {"a move in the node", R"JSON({"problem_id":"a","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab][bb];B[aa])","history_origin":"kSetupPosition"})JSON", "sgf"},
        {"a variation after the node", R"JSON({"problem_id":"a","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba](;B[aa]))","history_origin":"kSetupPosition"})JSON", "sgf"},
        {"no side to move", R"JSON({"problem_id":"a","sgf":"(;FF[4]GM[1]SZ[19]AB[aa])","history_origin":"kSetupPosition"})JSON", "sgf"},
        {"a side to move that is no colour", R"JSON({"problem_id":"a","sgf":"(;FF[4]GM[1]SZ[19]PL[X]AB[aa])","history_origin":"kSetupPosition"})JSON", "sgf"},
        {"a board of nine lines", R"JSON({"problem_id":"a","sgf":"(;FF[4]GM[1]SZ[9]PL[B]AB[aa])","history_origin":"kSetupPosition"})JSON", "sgf"},
        {"a stone of both colours", R"JSON({"problem_id":"a","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[aa]AW[aa])","history_origin":"kSetupPosition"})JSON", "sgf"},
        {"a stone listed twice", R"JSON({"problem_id":"a","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[aa][aa])","history_origin":"kSetupPosition"})JSON", "sgf"},
        {"another game than Go", R"JSON({"problem_id":"a","sgf":"(;FF[4]GM[2]SZ[19]PL[B]AB[aa])","history_origin":"kSetupPosition"})JSON", "sgf"},
        {"a base board that is not SGF", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kGameHistory","history_base_board":"none","pre_moves":[["B","ss"]]})JSON", "history_base_board"},
        {"a base board whose side to move is not the colour of the first move", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kGameHistory","history_base_board":"(;FF[4]GM[1]SZ[19]PL[W]AB[aa])","pre_moves":[["B","ss"]]})JSON", "pre_moves"},
        {"an omitted base board with White to move first", R"JSON({"problem_id":"a","sgf":"@","history_origin":"kGameHistory","pre_moves":[["W","ss"]]})JSON", "pre_moves"},
    };
    // The lengths that are too long to write out.
    std::string moves = "[";
    for (int index = 0; index < 401; ++index) {
        moves += (index > 0 ? "," : "") + std::string(index % 2 == 0 ? R"JSON(["B","pass"])JSON" : R"JSON(["W","pass"])JSON");
    }
    bad.push_back({"401 moves",
                   R"JSON({"problem_id":"a","sgf":"@","history_origin":"kGameHistory","pre_moves":)JSON" + moves + "]}",
                   "pre_moves"});
    bad.push_back({"a problem_id of 129 characters",
                   R"JSON({"problem_id":")JSON" + std::string(129, 'p') + R"JSON(","sgf":"@","history_origin":"kSetupPosition"})JSON",
                   "problem_id"});
    bad.push_back({"an sgf of more than 20,000 characters",
                   R"JSON({"problem_id":"a","sgf":"(;FF[4]GM[1]SZ[19]PL[B]C[)JSON" + std::string(20000, 'c') + R"JSON(]AB[aa])","history_origin":"kSetupPosition"})JSON",
                   "sgf"});
    bad.push_back({"a purpose of 257 characters",
                   R"JSON({"problem_id":"a","sgf":"@","history_origin":"kSetupPosition","purpose":")JSON" + std::string(257, 'p') +
                       R"JSON(","expected":{"framing_supported":true}})JSON",
                   "purpose"});
    for (const Bad& entry : bad) {
        SCOPED_TRACE(entry.name);
        // `@` in a line of the table stands in for a well-formed board.
        const std::string line = Filled(entry.line);
        EXPECT_EQ(FieldOf(line), entry.field) << ReasonOf(line) << "\n  the line was: " << line;
        if (entry.name.find("NUL") != std::string::npos) {
            // Refused for the NUL byte and where it stands, not for what a reader made of the rest.
            EXPECT_NE(ReasonOf(line).find("holds a NUL byte at offset "), std::string::npos) << ReasonOf(line);
        }
    }
}

// ---- the summary line -----------------------------------------------------------------------------------------

TEST(EvalSummaryTest, TheDesignExampleComesOutByteForByte) {
    // The eleven fields in the schema's order; nothing recommended is [] and null, never left out. The
    // problem's name comes from the caller, as text of any length.
    EXPECT_EQ(FormatEvalSummaryJson(DesignReport(), std::string_view("corner-two-eyes")), kTwoEyesSummary);
    EXPECT_EQ(FormatEvalSummaryJson(DesignReport(), std::string("corner-two-eyes")), kTwoEyesSummary);
}

TEST(EvalSummaryTest, TheMovesOfAReportComeInTheirOrderAndAPassIsCalledPass) {
    SolveReport report;
    report.best_status = LifeStatus::kDefenderUnfavorableKo;
    report.evidence_level = EvidenceLevel::kEngineEstimated;
    report.status_goal_achieved = false;
    report.tiebreak_optimization_completed = true;
    report.all_candidates_evaluated = true;
    report.root_optimality_confirmed = false;
    report.history_assumption = HistoryAssumption::kVerifiedHistory;
    report.stop_reason = StopReason::kSearchConverged;
    MoveEvalSummary first;
    first.move = MoveOrPass::from_coord(Coord{2, 17});
    first.status = report.best_status;
    first.evidence_level = report.evidence_level;
    MoveEvalSummary second = first;
    second.move = MoveOrPass::pass();
    report.best_moves = {first, second};
    report.goal_proving_move = first.move;
    const json line = json::parse(FormatEvalSummaryJson(report, "with-moves"));
    // Row 2, column 17: the column's letter first.
    EXPECT_EQ(line["best_moves"], (json{"rc", "pass"}));
    EXPECT_EQ(line["goal_proving_move"], "rc");
    EXPECT_TRUE(line["tiebreak_optimization_completed"].get<bool>());
    EXPECT_TRUE(line["all_candidates_evaluated"].get<bool>());
    EXPECT_EQ(line["history_assumption"], "kVerifiedHistory");
    EXPECT_EQ(line["stop_reason"], "kSearchConverged");
    EXPECT_EQ(line["status_goal_achieved"], false);
}

TEST(EvalSummaryTest, EveryEnumeratorHasTheNameTheSchemaLists) {
    // eval_summary.schema.json, as the bench spells it.
    const std::vector<std::string> statuses = {"kUnconditionalAlive", "kDefenderFavorableKo", "kSeki",
                                               "kDefenderUnfavorableKo", "kDead", "kUnknown"};
    const std::vector<std::string> evidences = {"kUnresolved", "kEngineEstimated", "kRuleProven"};
    const std::vector<std::string> assumptions = {"kFreshSetup", "kVerifiedHistory", "kIncompleteKoOnly"};
    const std::vector<std::string> stops = {
        "kRuleTerminated", "kSearchConverged", "kBudgetExhausted", "kTimeout", "kCancelled", "kFramingUnsupported",
        "kEngineError", "kIncompleteHistory", "kInvalidHistory", "kAmbiguousGoal", "kInvalidProblemConfig"};
    SolveReport report;
    const auto named = [&](const std::string& name) {
        const json line = json::parse(FormatEvalSummaryJson(report, "names"));
        return line[name].get<std::string>();
    };
    for (const LifeStatus status : {LifeStatus::kUnconditionalAlive, LifeStatus::kDefenderFavorableKo, LifeStatus::kSeki,
                                    LifeStatus::kDefenderUnfavorableKo, LifeStatus::kDead, LifeStatus::kUnknown}) {
        report.best_status = status;
        EXPECT_NE(std::find(statuses.begin(), statuses.end(), named("best_status")), statuses.end());
    }
    for (const EvidenceLevel evidence : {EvidenceLevel::kUnresolved, EvidenceLevel::kEngineEstimated,
                                         EvidenceLevel::kRuleProven}) {
        report.evidence_level = evidence;
        EXPECT_NE(std::find(evidences.begin(), evidences.end(), named("evidence_level")), evidences.end());
    }
    for (const HistoryAssumption assumption : {HistoryAssumption::kFreshSetup, HistoryAssumption::kVerifiedHistory,
                                               HistoryAssumption::kIncompleteKoOnly}) {
        report.history_assumption = assumption;
        EXPECT_NE(std::find(assumptions.begin(), assumptions.end(), named("history_assumption")), assumptions.end());
    }
    std::size_t namedStops = 0U;
    for (int code = 0; code <= 10; ++code) {
        report.stop_reason = static_cast<StopReason>(code);
        if (std::find(stops.begin(), stops.end(), named("stop_reason")) != stops.end()) {
            ++namedStops;
        }
    }
    EXPECT_EQ(namedStops, stops.size());
    // The eleven fields, in the order the schema lists them, and no other. (The loops left the report at
    // the last enumerator of each.)
    EXPECT_EQ(FormatEvalSummaryJson(report, "names"),
              R"JSON({"problem_id":"names","best_status":"kUnknown","evidence_level":"kRuleProven","best_moves":[],"goal_proving_move":null,"status_goal_achieved":false,"tiebreak_optimization_completed":false,"all_candidates_evaluated":false,"root_optimality_confirmed":false,"history_assumption":"kIncompleteKoOnly","stop_reason":"kInvalidProblemConfig"})JSON");
}

// ---- the service ----------------------------------------------------------------------------------------------

TEST(SolverServiceTest, ARecordThatNeedsNoQueryIsTheSolverSRootReport) {
    HoldingEngine engine(HoldingEngine::Answer::kWithLatencies);
    std::unique_ptr<TsumegoSolverService> service = ServiceWith(engine);
    ASSERT_NE(service, nullptr);
    const ImportedProblem imported = Import(kTwoEyesRecord);
    const auto solved = service->Solve(imported.problem, imported.problem_id);
    ASSERT_TRUE(solved.has_value()) << solved.error().message;
    EXPECT_EQ(FormatEvalSummaryJson(solved->report(), imported.problem_id), kTwoEyesSummary);
    EXPECT_EQ(engine.asked.load(), 0);
    EXPECT_EQ(service->engine(), nullptr);  // the engine was injected, not started from a manifest
    // The bundled export of the same run: the record the design example promises.
    const json trace = TraceOf(imported.problem, *solved, imported.problem_id, service->config().manifest_sha256);
    EXPECT_EQ(trace["stop_reason"], "kRuleTerminated");
    EXPECT_EQ(trace["best_status"], "kUnconditionalAlive");
    EXPECT_EQ(trace["entered_move_selection"], false);
    EXPECT_EQ(trace["query_diagnostics"].size(), 0U);
    EXPECT_EQ(trace["manifest_sha256"], std::string(64U, '0'));
}

// Requests the stop once the engine holds a query, so that the stop reaches a query in flight: the framing
// before the first query is work of its own (a good hundredth of a second and more), and nothing interrupts it.
class StopWhenHeld {
public:
    StopWhenHeld(HoldingEngine& engine, std::stop_source& stop)
        : thread_([this, &engine, &stop] {
              const int before = engine.asked.load();
              while (!giveUp.load() && engine.asked.load() == before) {
                  std::this_thread::sleep_for(std::chrono::milliseconds(2));
              }
              if (!giveUp.load()) {
                  std::this_thread::sleep_for(std::chrono::milliseconds(40));
                  stop.request_stop();
              }
          }) {}

    ~StopWhenHeld() {
        giveUp.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    StopWhenHeld(const StopWhenHeld&) = delete;
    StopWhenHeld& operator=(const StopWhenHeld&) = delete;

private:
    std::atomic<bool> giveUp{false};
    std::thread thread_;
};

// A deadline the solver reaches only once it has asked the engine: framing alone takes about as long as
// this on the machine of the run, and the solver answers kTimeout before the first query when the
// deadline is shorter.
std::uint32_t DeadlineBeyondFraming(const TsumegoProblem& problem) {
    const Clock::time_point begun = Clock::now();
    const auto root = EvaluateRootProblem(problem);
    if (root) {
        (void)FrameTsumegoProblem(problem, root->context, FramingConfig{});
    }
    const auto framing = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begun).count();
    return static_cast<std::uint32_t>(framing) * 4U + 400U;
}

TEST(SolverServiceTest, ASolveIsEndedByTheCallerAndTheServiceGoesOn) {
    HoldingEngine engine(HoldingEngine::Answer::kWithLatencies);
    std::unique_ptr<TsumegoSolverService> service = ServiceWith(engine);
    ASSERT_NE(service, nullptr);
    TsumegoProblem problem = EnclosedCorner();
    problem.budget.timeout_ms = DeadlineBeyondFraming(problem);
    CountingSink sink;
    {
        std::stop_source stop;
        StopWhenHeld whenHeld(engine, stop);
        const auto solved = service->Solve(problem, "ended-by-the-caller", stop.get_token(), &sink);
        ASSERT_TRUE(solved.has_value()) << solved.error().message;
        EXPECT_EQ(solved->report().stop_reason, StopReason::kCancelled);
        EXPECT_EQ(sink.completed.load(), 1);
    }
    EXPECT_GT(engine.asked.load(), 0);
    // Every query the engine was asked was stopped, and none is left held.
    EXPECT_EQ(engine.asked.load(), engine.stopped.load());
    EXPECT_EQ(engine.returned.load(), engine.asked.load());

    // A token that is stopped already ends the solve before it starts: nothing is asked.
    std::stop_source atOnce;
    atOnce.request_stop();
    const int askedBefore = engine.asked.load();
    const auto stoppedAlready = service->Solve(problem, "stopped-already", atOnce.get_token());
    ASSERT_TRUE(stoppedAlready.has_value()) << stoppedAlready.error().message;
    EXPECT_EQ(stoppedAlready->report().stop_reason, StopReason::kCancelled);
    EXPECT_EQ(engine.asked.load(), askedBefore);

    // The service is none the worse: a problem that needs no query answers again.
    const ImportedProblem imported = Import(kTwoEyesRecord);
    const auto after = service->Solve(imported.problem, imported.problem_id);
    ASSERT_TRUE(after.has_value()) << after.error().message;
    EXPECT_EQ(after->report().stop_reason, StopReason::kRuleTerminated);
}

TEST(SolverServiceTest, AQueryCancelledByTheCallerCarriesTheTwoLatenciesOfItsResultOrNone) {
    for (const HoldingEngine::Answer answer : {HoldingEngine::Answer::kWithLatencies,
                                               HoldingEngine::Answer::kWithoutLatencies}) {
        SCOPED_TRACE(answer == HoldingEngine::Answer::kWithLatencies ? "with latencies" : "without latencies");
        HoldingEngine engine(answer);
        std::unique_ptr<TsumegoSolverService> service = ServiceWith(engine);
        ASSERT_NE(service, nullptr);
        TsumegoProblem problem = EnclosedCorner();
        problem.budget.timeout_ms = DeadlineBeyondFraming(problem);
        std::stop_source stop;
        StopWhenHeld whenHeld(engine, stop);
        const auto solved = service->Solve(problem, "cancelled-queries", stop.get_token());
        ASSERT_TRUE(solved.has_value()) << solved.error().message;
        EXPECT_EQ(solved->report().stop_reason, StopReason::kCancelled);
        const json trace = TraceOf(problem, *solved, "cancelled-queries", service->config().manifest_sha256);
        ASSERT_FALSE(trace["query_diagnostics"].empty());
        for (const json& query : trace["query_diagnostics"]) {
            // The schema's rule: the pair on a query that was cancelled, numbers or nulls, never one alone.
            EXPECT_EQ(query["completion_reason"], "cancelled") << query["query_id"];
            if (answer == HoldingEngine::Answer::kWithLatencies) {
                EXPECT_EQ(query["cancel_dispatch_ms"], 1.5) << query["query_id"];
                EXPECT_EQ(query["stop_confirm_ms"], 2.5) << query["query_id"];
            } else {
                // The result carried no sample: a pair of nulls, never a zero.
                EXPECT_TRUE(query["cancel_dispatch_ms"].is_null()) << query["query_id"];
                EXPECT_TRUE(query["stop_confirm_ms"].is_null()) << query["query_id"];
            }
        }
    }
}

TEST(SolverServiceTest, AQueryEndedByTheDeadlineIsATimeoutAndCarriesNoLatencies) {
    // The deadline stops the queries in flight; the solver returns on its own, with kTimeout. The engine's
    // answers carry latencies all the same, but the deadline is not the caller's cancel: the schema keeps
    // the pair for cancelled queries only, so the record holds none.
    HoldingEngine engine(HoldingEngine::Answer::kWithLatencies);
    std::unique_ptr<TsumegoSolverService> service = ServiceWith(engine);
    ASSERT_NE(service, nullptr);
    TsumegoProblem problem = EnclosedCorner();
    problem.budget.timeout_ms = DeadlineBeyondFraming(problem);
    const Clock::time_point begun = Clock::now();
    const auto solved = service->Solve(problem, "past-its-deadline");
    const auto taken = Clock::now() - begun;
    ASSERT_TRUE(solved.has_value()) << solved.error().message;
    EXPECT_EQ(solved->report().stop_reason, StopReason::kTimeout);
    // It ended with its deadline, long before the guard's graces (a minute each).
    EXPECT_GE(taken, std::chrono::milliseconds(problem.budget.timeout_ms));
    EXPECT_LT(taken, std::chrono::milliseconds(problem.budget.timeout_ms) + std::chrono::seconds(30));
    EXPECT_GT(engine.stopped.load(), 0);
    EXPECT_EQ(engine.returned.load(), engine.asked.load());
    const json trace = TraceOf(problem, *solved, "past-its-deadline", service->config().manifest_sha256);
    ASSERT_FALSE(trace["query_diagnostics"].empty());
    for (const json& query : trace["query_diagnostics"]) {
        EXPECT_EQ(query["completion_reason"], "timeout") << query["query_id"];
        EXPECT_TRUE(query["cancel_dispatch_ms"].is_null()) << query["query_id"];
        EXPECT_TRUE(query["stop_confirm_ms"].is_null()) << query["query_id"];
    }
}

TEST(SolverServiceTest, TheGuardStopsASolvePastItsDeadlineAndLetsTheCallerGoWhenItStays) {
    // An engine that ignores its stop: the solver's deadline cancels the query and the solve stays.
    const auto engine = std::make_shared<HoldingEngine>(HoldingEngine::Answer::kNever);
    SolverServiceOptions options;
    options.stop_grace = std::chrono::milliseconds(60);
    options.abandon_grace = std::chrono::milliseconds(60);
    auto made = TsumegoSolverService::Create(engine, SolverServiceConfig{}, options);
    ASSERT_TRUE(made.has_value()) << made.error().message;
    std::unique_ptr<TsumegoSolverService> service = std::move(*made);
    TsumegoProblem problem = EnclosedCorner();
    problem.budget.timeout_ms = DeadlineBeyondFraming(problem);
    const Clock::time_point begun = Clock::now();
    const auto solved = service->Solve(problem, "never-returns");
    const auto taken = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begun);
    ASSERT_FALSE(solved.has_value());
    EXPECT_EQ(solved.error().code, SolverServiceErrorCode::kSolveHung);
    EXPECT_NE(solved.error().message.find("stopped 60 ms ago"), std::string::npos) << solved.error().message;
    // The solver's own deadline does not end it here, because the engine ignores the stop: the guard's two
    // graces do, after the solver gave the deadline its grace.
    EXPECT_GE(taken, std::chrono::milliseconds(problem.budget.timeout_ms) + std::chrono::milliseconds(120));
    EXPECT_LT(taken, std::chrono::milliseconds(problem.budget.timeout_ms) + std::chrono::seconds(30));
    EXPECT_GT(engine->asked.load(), 0);
    EXPECT_EQ(engine->stopped.load(), engine->asked.load());
    EXPECT_EQ(engine->returned.load(), 0);
    // The service is not kept by a solve it gave up on, and goes on answering.
    const ImportedProblem imported = Import(kTwoEyesRecord);
    const auto after = service->Solve(imported.problem, imported.problem_id);
    ASSERT_TRUE(after.has_value()) << after.error().message;
    EXPECT_EQ(after->report().stop_reason, StopReason::kRuleTerminated);
    // Nor does the object wait for it: the engine is let go only now, and the solve it left behind ends
    // on the service's thread, which the object no longer waits for.
    const Clock::time_point closing = Clock::now();
    service.reset();
    EXPECT_LT(Clock::now() - closing, std::chrono::seconds(5));
    engine->Release();
    const Clock::time_point letGo = Clock::now();
    while (engine->returned.load() < engine->asked.load() && Clock::now() - letGo < std::chrono::seconds(10)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    EXPECT_EQ(engine->returned.load(), engine->asked.load());
}

TEST(SolverServiceTest, SeveralCallersSolveAtOnce) {
    HoldingEngine engine(HoldingEngine::Answer::kWithLatencies);
    std::unique_ptr<TsumegoSolverService> service = ServiceWith(engine);
    ASSERT_NE(service, nullptr);
    const TsumegoProblem settledByRule = Import(kTwoEyesRecord).problem;
    TsumegoProblem reachingTheEngine = EnclosedCorner();
    reachingTheEngine.budget.timeout_ms = DeadlineBeyondFraming(reachingTheEngine);
    constexpr int kCallers = 4;
    constexpr int kEach = 4;
    std::atomic<int> ruleTerminated{0};
    std::atomic<int> cancelled{0};
    std::vector<std::thread> callers;
    for (int index = 0; index < kCallers; ++index) {
        callers.emplace_back([&, index] {
            for (int round = 0; round < kEach; ++round) {
                const std::string name = "caller-" + std::to_string(index) + "-" + std::to_string(round);
                if (index % 2 == 0) {
                    const auto solved = service->Solve(settledByRule, name);
                    if (solved && solved->report().stop_reason == StopReason::kRuleTerminated) {
                        ++ruleTerminated;
                    }
                } else {
                    // Half of them hold the engine and are ended by their own caller.
                    std::stop_source stop;
                    StopWhenHeld whenHeld(engine, stop);
                    const auto solved = service->Solve(reachingTheEngine, name, stop.get_token());
                    if (solved && solved->report().stop_reason == StopReason::kCancelled) {
                        ++cancelled;
                    }
                }
            }
        });
    }
    for (std::thread& caller : callers) {
        caller.join();
    }
    EXPECT_EQ(ruleTerminated.load(), kCallers / 2 * kEach);
    EXPECT_EQ(cancelled.load(), kCallers / 2 * kEach);
    EXPECT_GT(engine.asked.load(), 0);
    // Nothing is left held: every query asked was stopped and answered.
    EXPECT_EQ(engine.stopped.load(), engine.asked.load());
    EXPECT_EQ(engine.returned.load(), engine.asked.load());
}

TEST(SolverServiceTest, TheSinkHearsTheEndOfTheSolveOnceAndNothingAfterTheCallReturned) {
    HoldingEngine engine(HoldingEngine::Answer::kWithLatencies);
    std::unique_ptr<TsumegoSolverService> service = ServiceWith(engine);
    ASSERT_NE(service, nullptr);
    CountingSink sink;
    const ImportedProblem imported = Import(kTwoEyesRecord);
    const auto solved = service->Solve(imported.problem, imported.problem_id, std::stop_token{}, &sink);
    ASSERT_TRUE(solved.has_value()) << solved.error().message;
    EXPECT_EQ(sink.completed.load(), 1);
    const int eventsAtReturn = sink.events.load();
    EXPECT_GE(eventsAtReturn, 1);
    // Nothing reaches a sink after `Solve` returned, in particular when the next solve has none.
    const auto next = service->Solve(imported.problem, imported.problem_id);
    ASSERT_TRUE(next.has_value()) << next.error().message;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(sink.events.load(), eventsAtReturn);
}

TEST(SolverServiceTest, WhatIsRefusedAtCreation) {
    const auto noEngine = TsumegoSolverService::Create(nullptr, SolverServiceConfig{});
    ASSERT_FALSE(noEngine.has_value());
    EXPECT_EQ(noEngine.error().code, SolverServiceErrorCode::kEngine);
    HoldingEngine engine(HoldingEngine::Answer::kWithLatencies);
    // A guard of negative time is no guard.
    SolverServiceOptions negative;
    negative.stop_grace = std::chrono::milliseconds(-1);
    const auto refused = TsumegoSolverService::Create(
        std::shared_ptr<IKataGoClient>(&engine, [](IKataGoClient*) {}), SolverServiceConfig{}, negative);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().code, SolverServiceErrorCode::kConfiguration);
    // A guard of no time at all is one: the solve is stopped at its deadline and given up at once.
    SolverServiceOptions atOnce;
    atOnce.stop_grace = std::chrono::milliseconds(0);
    atOnce.abandon_grace = std::chrono::milliseconds(0);
    std::unique_ptr<TsumegoSolverService> service = ServiceWith(engine, atOnce);
    ASSERT_NE(service, nullptr);
    const ImportedProblem imported = Import(kTwoEyesRecord);
    const auto settled = service->Solve(imported.problem, imported.problem_id);
    ASSERT_TRUE(settled.has_value()) << settled.error().message;
    EXPECT_EQ(settled->report().stop_reason, StopReason::kRuleTerminated);
    EXPECT_EQ(engine.asked.load(), 0);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
