// T3.4: the smoke test against the real KataGo v1.18.2, the frozen b18c384nbt weights and the platform
// manifest. One process starts the engines once, through the entry the solver uses (OpenKataGoClient, so the
// kCore hash check is part of the smoke), and every case shares them.
//
// Skipped unless TSUMEGO_LIVE_MANIFEST names engine_manifest.<os>.json. A relative path is looked up under the
// source tree first, so the acceptance command works from any build directory. The engine root is
// $TSUMEGO_ENGINE_ROOT, or whatever the manifest loader picks by default.
//
// Positions. `Opening` is four stones on an otherwise empty board: a wide-open root, over three hundred legal
// moves. `FramedCorner` is a corner group inside white background that has two eyes, the shape every solver
// query has: the candidates are the open points of the corner and nothing else.
//
// Cancellation. A stopped request gets a budget far above what the engine reaches before the stop, so it is
// still searching when terminate arrives. The gates of the design document are checked on a framed position,
// the shape of the solver's own queries, and the same hundred cancels are then repeated on the wide-open root
// for the record: a stop is confirmed once the search has left the neural-net evaluation it has in flight and
// the engine has written the final package of whatever it has searched, and a wide-open root has ten times the
// candidates of a corner to report. The gated run also reports its stops in segments, differenced per request:
// the terminate written, the final package read, the caller resumed.
//
// Measured figures go to stdout twice: inside the cases (gtest shows them for a failed case, and ctest keeps
// them in Testing/Temporary/LastTest.log) and as one block after the cases.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio.hpp>

#ifdef _WIN32
#ifdef _DEBUG
#include <crtdbg.h>
#endif
#endif

#include "engine/katago_client.hpp"
#include "engine/protocol_codec.hpp"

namespace {

namespace net = boost::asio;
using namespace tsumego::v1;
using Clock = std::chrono::steady_clock;
using Outcome = Expected<KataGoResult, EngineError>;

// The gates of the design document's cancel-latency breakdown: from request_stop() to the terminate in the
// engine's stdin below 5 ms for every sample; from the terminate written to the final package of the query
// P95 below 50 ms.
constexpr double kDispatchGateMs = 5.0;
constexpr double kStopConfirmGateP95Ms = 50.0;
constexpr std::size_t kCancels = 100;
constexpr std::chrono::milliseconds kDwell{50};
constexpr std::uint32_t kCancelBudget = 200000;  // visits: no backend gets there within the dwell

// Any one request must answer within this; Eigen on a CPU is the slowest backend this may meet.
constexpr std::chrono::milliseconds kRequestLimit{300'000};

std::string EnvironmentVariable(const char* name) {
#if defined(_WIN32)
    char* value = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&value, &size, name) != 0 || value == nullptr) {
        return {};
    }
    std::string text(value);
    free(value);
    return text;
#else
    const char* value = std::getenv(name);
    return value != nullptr ? value : "";
#endif
}

std::string MillisecondsText(const Clock::duration duration) {
    return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
}

std::string Decimals(const double value) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.3f", value);
    return buffer;
}

// Same rank as the client's P95: the sample at ceil(fraction * n) - 1 of the sorted samples.
double Percentile(std::vector<double> samples, const double fraction) {
    if (samples.empty()) {
        return 0.0;
    }
    const std::size_t index = static_cast<std::size_t>(std::ceil(fraction * static_cast<double>(samples.size()))) - 1U;
    std::nth_element(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(index), samples.end());
    return samples[index];
}

[[noreturn]] void EndStuckProcess(const char* where) {
    std::fprintf(stderr, "\n*** %s: a coroutine did not stop within the hard limit; ending the process ***\n",
                 where);
    std::fflush(stderr);
    std::_Exit(99);
}

std::string ExceptionText(const std::exception_ptr error) {
    try {
        std::rethrow_exception(error);
    } catch (const std::exception& error_text) {
        return error_text.what();
    } catch (...) {
        return "an exception that is not a std::exception";
    }
}

// ---- running coroutines -----------------------------------------------------------------------------------------

// Runs `body` as a child coroutine and gives up on it after `limit`: a body that is still suspended then is
// cancelled, which the client answers by abandoning the query.
template <typename T>
net::awaitable<T> Within(net::awaitable<T> body, const std::chrono::milliseconds limit) {
    struct Watchdog {
        explicit Watchdog(const net::any_io_executor& executor) : timer(executor) {}
        net::steady_timer timer;
        net::cancellation_signal signal;
        bool timed_out = false;
    };
    // Shared with the timer's handler, which may outlive this frame once the timer has been cancelled.
    const auto watch = std::make_shared<Watchdog>(co_await net::this_coro::executor);
    watch->timer.expires_after(limit);
    watch->timer.async_wait([watch](const boost::system::error_code& error) {
        if (!error) {
            watch->timed_out = true;
            watch->signal.emit(net::cancellation_type::terminal);
        }
    });
    try {
        T value = co_await net::co_spawn(co_await net::this_coro::executor, std::move(body),
                                         net::bind_cancellation_slot(watch->signal.slot(), net::use_awaitable));
        watch->timer.cancel();
        if (watch->timed_out) {
            throw std::runtime_error("the coroutine did not finish within the time limit");
        }
        co_return std::move(value);
    } catch (...) {
        watch->timer.cancel();
        if (watch->timed_out) {
            throw std::runtime_error("the coroutine did not finish within the time limit");
        }
        throw;
    }
}

// Runs one coroutine on a fresh io_context, on the calling thread, and returns what it returns.
template <typename T>
T RunCoro(net::awaitable<T> body, const std::chrono::milliseconds limit = kRequestLimit) {
    net::io_context io;
    std::optional<T> result;
    std::exception_ptr failure;
    net::steady_timer hard_limit(io);
    hard_limit.expires_after(limit + std::chrono::seconds(60));
    hard_limit.async_wait([](const boost::system::error_code& error) {
        if (!error) {
            EndStuckProcess("Run");
        }
    });
    net::co_spawn(io, Within(std::move(body), limit), [&](std::exception_ptr error, T value) {
        hard_limit.cancel();  // a pending timer would keep run() from returning
        if (error) {
            failure = std::move(error);
        } else {
            result.emplace(std::move(value));
        }
    });
    io.run();
    if (failure) {
        std::rethrow_exception(failure);
    }
    return std::move(*result);
}

// Runs `count` coroutines made by `body(index)` at once on one io_context, on the calling thread.
std::vector<Outcome> RunAll(const std::size_t count,
                            const std::function<net::awaitable<Outcome>(std::size_t)>& body,
                            const std::chrono::milliseconds limit = kRequestLimit) {
    net::io_context io;
    std::vector<Outcome> outcomes(count);
    std::vector<std::string> problems;
    std::size_t finished = 0;
    net::steady_timer hard_limit(io);
    hard_limit.expires_after(limit + std::chrono::seconds(60));
    hard_limit.async_wait([](const boost::system::error_code& error) {
        if (!error) {
            EndStuckProcess("RunAll");
        }
    });
    for (std::size_t index = 0; index < count; ++index) {
        net::co_spawn(io, Within(body(index), limit),
                      [&, index](std::exception_ptr error, Outcome outcome) {
                          if (error) {
                              problems.push_back(ExceptionText(error) + " (request " + std::to_string(index) + ")");
                          } else {
                              outcomes[index] = std::move(outcome);
                          }
                          if (++finished == count) {
                              hard_limit.cancel();
                          }
                      });
    }
    io.run();
    for (const std::string& problem : problems) {
        ADD_FAILURE() << problem;
    }
    return outcomes;
}

bool WaitForIdle(KataGoClient& engine, const std::chrono::milliseconds limit) {
    const Clock::time_point deadline = Clock::now() + limit;
    for (;;) {
        const KataGoClientStats stats = engine.Stats();
        if (stats.in_flight == 0 && stats.queued == 0) {
            return true;
        }
        if (Clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// After a request failed and the client replaced an engine: wait until the pool is complete again, so that
// the next request is a real one and not one queued behind a start-up.
bool WaitForEngines(KataGoClient& engine, const std::size_t processes, const std::chrono::milliseconds limit) {
    const Clock::time_point deadline = Clock::now() + limit;
    for (;;) {
        const KataGoClientStats stats = engine.Stats();
        if (stats.process_count == processes) {
            return WaitForIdle(engine, std::chrono::seconds(5));
        }
        if (Clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

// The query is passed by value: a reference would dangle once the coroutine outlives its call.
net::awaitable<Outcome> Analyze(KataGoClient& client, const KataGoQuery query) {
    co_return co_await client.async_analyze(query, std::stop_source{}.get_token());
}

// ---- positions ---------------------------------------------------------------------------------------------------

MoveOrPass Point(const std::uint8_t row, const std::uint8_t col) {
    return MoveOrPass::from_coord(Coord{row, col});
}

// Black Q16 and D4, white D16 and Q4; black plays first. Nothing else on the board.
KataGoQuery Opening(const std::string& id, const std::uint32_t visits, const std::vector<ColoredMove>& moves = {}) {
    KataGoQuery query;
    query.query_id = id;
    query.initial_framed_board.black_stones.set(Coord{3, 15});
    query.initial_framed_board.black_stones.set(Coord{15, 3});
    query.initial_framed_board.white_stones.set(Coord{3, 3});
    query.initial_framed_board.white_stones.set(Coord{15, 15});
    query.initial_player = Color::kBlack;
    query.defender_color = Color::kBlack;
    query.calibrated_komi = 0.5f;
    query.max_visits = visits;
    query.moves = moves;
    return query;
}

// The shape of every solver query. The lower-right corner (rows 12..18, columns 12..18) is the target: a black
// L along the bottom edge and the left side of the corner. Everything around it is white background, with two
// eyes at A19 and G13, so the background is unconditionally alive and no move outside the corner is worth a
// search: the candidates are the 38 open points of the corner. The komi is calibrated as the solver does for
// each probe board: white owns the rest of the board (the engine puts black about 326 points behind at komi
// 0.5), so the corner decides the game only with a komi near that figure.
KataGoQuery FramedCorner(const std::string& id, const std::uint32_t visits,
                         const std::vector<ColoredMove>& moves = {}) {
    KataGoQuery query;
    query.query_id = id;
    BoardState& board = query.initial_framed_board;
    for (std::uint8_t row = 0; row < 19; ++row) {
        for (std::uint8_t col = 0; col < 19; ++col) {
            if (row <= 11 || col <= 11) {
                board.white_stones.set(Coord{row, col});
            }
        }
    }
    board.white_stones.reset(Coord{0, 0});
    board.white_stones.reset(Coord{6, 6});
    for (const Coord& coord : {Coord{14, 12}, Coord{15, 12}, Coord{16, 12}, Coord{17, 12}, Coord{18, 12},
                               Coord{18, 13}, Coord{18, 14}, Coord{18, 15}, Coord{18, 16}}) {
        board.black_stones.set(coord);
    }
    query.initial_player = Color::kBlack;
    query.defender_color = Color::kBlack;
    query.calibrated_komi = -300.0f;
    query.max_visits = visits;
    query.moves = moves;
    return query;
}

bool Contains(const std::vector<MoveOrPass>& list, const MoveOrPass move) {
    return std::find(list.begin(), list.end(), move) != list.end();
}

// ---- the one engine start of this process --------------------------------------------------------------------

struct Live {
    std::filesystem::path manifest_path;
    std::optional<EngineManifest> manifest;  // read without hashing: the figures of the report
    std::unique_ptr<KataGoClient> client;
    std::string error;
    Clock::duration start_up{};
    std::vector<std::string> report;
    std::uint64_t plain_requests = 0;  // answered or not, outside the cancel runs
};

Live g_live;
std::once_flag g_start_once;

std::filesystem::path ResolveManifest(const std::string& named) {
    const std::filesystem::path path(named);
    if (path.is_absolute()) {
        return path;
    }
    const std::filesystem::path under_source = std::filesystem::path(TSUMEGO_SOURCE_DIR) / path;
    return std::filesystem::is_regular_file(under_source) ? under_source : std::filesystem::absolute(path);
}

const char* BackendName(const EngineBackend backend) {
    switch (backend) {
        case EngineBackend::kCudaCudnn:
            return "cuda-cudnn";
        case EngineBackend::kTensorRT:
            return "tensorrt";
        case EngineBackend::kOpenCLEigen:
            return "opencl-eigen";
        case EngineBackend::kMetal:
            return "metal";
        case EngineBackend::kEigen:
            return "eigen";
    }
    return "unknown";
}

void StartLive() {
    try {
        const std::filesystem::path path = ResolveManifest(EnvironmentVariable("TSUMEGO_LIVE_MANIFEST"));
        g_live.manifest_path = path;
        ManifestLoadOptions identity;
        identity.verification = ManifestVerification::kIdentity;
        const Expected<EngineManifest, EngineError> manifest = LoadEngineManifest(path, identity);
        if (!manifest.has_value()) {
            g_live.error = "engine manifest " + path.string() + " cannot be read: [code " +
                           std::to_string(static_cast<int>(manifest.error().code)) + "] " + manifest.error().message;
            return;
        }
        g_live.manifest = *manifest;
        const Clock::time_point begun = Clock::now();
        // The solver's entry: it refuses to start unless the binary, the weights and the config hash to what
        // the manifest froze.
        Expected<std::unique_ptr<KataGoClient>, EngineError> client = OpenKataGoClient(path);
        g_live.start_up = Clock::now() - begun;
        if (!client.has_value()) {
            g_live.error = "the engine did not start from " + path.string() + ": [code " +
                           std::to_string(static_cast<int>(client.error().code)) + "] " + client.error().message +
                           "\n  engine root in use: " + g_live.manifest->engine_root.string() +
                           " (set TSUMEGO_ENGINE_ROOT to change it)";
            return;
        }
        g_live.client = std::move(client.value());
    } catch (const std::exception& error) {
        g_live.error = std::string("starting the engine threw: ") + error.what();
    }
}

// Starts the engines on first use. Skips the calling case when no manifest is named; fails it when the
// engines cannot be started from the one that is.
void AcquireEngine(KataGoClient*& engine) {
    engine = nullptr;
    if (EnvironmentVariable("TSUMEGO_LIVE_MANIFEST").empty()) {
        GTEST_SKIP() << "TSUMEGO_LIVE_MANIFEST is not set: name bench/manifests/engine_manifest.<os>.json"
                        " to run the real-engine smoke test";
    }
    std::call_once(g_start_once, StartLive);
    if (g_live.client == nullptr) {
        FAIL() << g_live.error;
    }
    engine = g_live.client.get();
}

// Fails the case when the request did not answer with a result; nullptr then.
const KataGoResult* Answered(const Outcome& outcome, const char* what) {
    if (!outcome.has_value()) {
        ADD_FAILURE() << what << " answered engine error " << static_cast<int>(outcome.error().code) << ": "
                      << outcome.error().message;
        return nullptr;
    }
    return &outcome.value();
}

void ExpectOwnership(const std::optional<std::array<float, 361>>& ownership, const char* what) {
    ASSERT_TRUE(ownership.has_value()) << what << ": the package has no ownership";
    for (const float value : *ownership) {
        ASSERT_GE(value, -1.0f) << what << ": ownership outside [-1, 1]";
        ASSERT_LE(value, 1.0f) << what << ": ownership outside [-1, 1]";
    }
}

// What every plain request must come back with: a finished search of at least its budget, candidates with
// their ownership, and the ownership of the root.
void ExpectAnswer(const KataGoResult& result, const KataGoQuery& query) {
    EXPECT_FALSE(result.no_results) << query.query_id;
    EXPECT_FALSE(result.was_cancelled) << query.query_id;
    // A request that was never stopped carries no cancel latencies.
    EXPECT_FALSE(result.cancel_timing.has_value()) << query.query_id;
    EXPECT_GE(result.root_visits, query.max_visits) << query.query_id;
    EXPECT_LE(result.root_visits, 2 * query.max_visits + 256u) << query.query_id;
    EXPECT_GE(result.root_winrate_defender, 0.0) << query.query_id;
    EXPECT_LE(result.root_winrate_defender, 1.0) << query.query_id;
    EXPECT_FALSE(result.move_infos.empty()) << query.query_id;
    ExpectOwnership(result.root_ownership_defender, query.query_id.c_str());
    for (const MoveEvalInfo& info : result.move_infos) {
        EXPECT_TRUE(info.ownership_defender.has_value()) << query.query_id << ": move "
                                                         << ToKataGoLocation(info.move) << " has no ownership";
    }
}

std::string AnswerText(const KataGoResult& result) {
    std::string text = "visits=" + std::to_string(result.root_visits) + " winrate(defender)=" +
                       Decimals(result.root_winrate_defender) + " lead(defender)=" +
                       Decimals(result.root_score_lead_defender) + " moves=" +
                       std::to_string(result.move_infos.size());
    if (result.no_results) {
        text += " noResults";
    }
    if (result.was_cancelled) {
        text += " cancelled";
    }
    return text;
}

// One plain request as the cases get it. The outcome is kept here, and the result is looked up in it whenever
// it is asked for: this object is returned by value, so a pointer to its own member, stored while the object
// was made, would refer to a local that is gone unless the compiler happened to elide the copy.
struct Reply {
    Outcome outcome;
    // The result when the engine answered; nullptr after an engine error, which Ask reported.
    [[nodiscard]] const KataGoResult* result() const { return outcome.has_value() ? &outcome.value() : nullptr; }
};

// ---- cancelling a request that is searching ----------------------------------------------------------------------

struct CancelSample {
    bool answered = false;       // the request came back with a result
    bool cancelled = false;      // ... saying was_cancelled
    bool no_results = false;     // ... and the engine had no result yet when it stopped
    std::uint32_t visits = 0;
    std::size_t moves = 0;
    std::size_t in_flight_at_stop = 0;
    double stop_to_done_ms = 0.0;  // request_stop() to this caller resuming, measured here
    // The two latencies the result carried on its own; none when the result came without them.
    bool has_timing = false;
    double dispatch_ms = 0.0;      // request_stop() to the terminate written
    double confirm_ms = 0.0;       // the terminate written to the final package read
    EngineErrorCode code = EngineErrorCode::kProtocolError;
    std::string message;
};

// Submits `query`, and stops it `dwell` later from a timer on the same io_context; says whether it answered.
net::awaitable<bool> CancelAfter(KataGoClient& client, CancelSample& sample, const KataGoQuery query,
                                 const std::chrono::milliseconds dwell) {
    struct Stop {
        std::stop_source source;
        Clock::time_point at{};
        std::size_t in_flight = 0;
    };
    // Owned by the timer's handler too: it may still be queued when this frame is gone.
    const auto stop = std::make_shared<Stop>();
    const auto timer = std::make_shared<net::steady_timer>(co_await net::this_coro::executor);
    timer->expires_after(dwell);
    timer->async_wait([client = &client, stop, timer](const boost::system::error_code& error) {
        if (error) {
            return;
        }
        stop->in_flight = client->Stats().in_flight;
        stop->at = Clock::now();
        stop->source.request_stop();
    });
    const Outcome outcome = co_await client.async_analyze(query, stop->source.get_token());
    sample.stop_to_done_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - stop->at).count();
    timer->cancel();
    sample.in_flight_at_stop = stop->in_flight;
    if (!outcome.has_value()) {
        sample.code = outcome.error().code;
        sample.message = outcome.error().message;
        co_return false;
    }
    sample.answered = true;
    sample.cancelled = outcome.value().was_cancelled;
    sample.no_results = outcome.value().no_results;
    sample.visits = outcome.value().root_visits;
    sample.moves = outcome.value().move_infos.size();
    if (outcome.value().cancel_timing.has_value()) {
        sample.has_timing = true;
        sample.dispatch_ms = outcome.value().cancel_timing->cancel_dispatch_ms;
        sample.confirm_ms = outcome.value().cancel_timing->stop_confirm_ms;
    }
    co_return true;
}

struct CancelRun {
    KataGoClientStats before;
    KataGoClientStats after;
    std::size_t answered = 0;
    std::size_t cancelled = 0;
    std::size_t no_results = 0;
    std::size_t searching_at_stop = 0;  // requests that were in flight when stopped
    std::size_t with_timing = 0;        // ... whose result carried the two latencies
    std::uint32_t least_visits = 0;
    std::uint32_t most_visits = 0;
    std::size_t most_moves = 0;
    std::vector<double> stop_to_done_ms;
    std::vector<double> dispatch_ms;    // the latencies as each result carried them
    std::vector<double> confirm_ms;
};

CancelRun RunCancels(KataGoClient& engine, const std::function<KataGoQuery()>& make,
                     const std::chrono::milliseconds dwell) {
    CancelRun run;
    run.before = engine.Stats();
    run.least_visits = UINT32_MAX;
    for (std::size_t index = 0; index < kCancels; ++index) {
        CancelSample sample;
        RunCoro(CancelAfter(engine, sample, make(), dwell));
        EXPECT_TRUE(sample.answered) << "cancel " << index << ": engine error " << static_cast<int>(sample.code)
                                    << ": " << sample.message;
        if (!sample.answered) {
            // A failed request is one that ended in a fault restart. The rest of the run continues on a
            // complete pool, so that it stays a run of requests that were searching when they were stopped.
            EXPECT_TRUE(WaitForEngines(engine, run.before.process_count, std::chrono::seconds(600)))
                << "cancel " << index << ": the engine pool did not recover within 600 s";
            continue;
        }
        EXPECT_TRUE(sample.cancelled) << "cancel " << index << ": the request finished instead of being stopped ("
                                      << sample.visits << " visits)";
        // The final package of a stopped search: either the engine had no result yet, or a partial search.
        if (sample.no_results) {
            EXPECT_EQ(sample.visits, 0u) << "cancel " << index;
            EXPECT_TRUE(sample.moves == 0) << "cancel " << index;
        } else {
            EXPECT_GE(sample.visits, 1u) << "cancel " << index;
            EXPECT_NE(sample.moves, 0u) << "cancel " << index;
        }
        run.answered += sample.answered ? 1 : 0;
        run.cancelled += sample.cancelled ? 1 : 0;
        run.no_results += sample.no_results ? 1 : 0;
        run.searching_at_stop += sample.in_flight_at_stop == 1 ? 1 : 0;
        run.least_visits = std::min(run.least_visits, sample.visits);
        run.most_visits = std::max(run.most_visits, sample.visits);
        run.most_moves = std::max(run.most_moves, sample.moves);
        run.stop_to_done_ms.push_back(sample.stop_to_done_ms);
        // A request that was in the engine when it was stopped was confirmed by its final package, and so
        // was timed from the stop to that package: its result carries both latencies. One that was still
        // waiting for a slot was never sent, and carries none.
        if (sample.cancelled && sample.in_flight_at_stop == 1) {
            EXPECT_TRUE(sample.has_timing) << "cancel " << index << ": a request that was searching when it was "
                                              "stopped came back without its two latencies";
        } else {
            EXPECT_FALSE(sample.has_timing) << "cancel " << index << ": a request that was not in the engine when "
                                                                        "it was stopped carries latencies";
        }
        run.with_timing += sample.has_timing ? 1 : 0;
        if (sample.has_timing) {
            run.dispatch_ms.push_back(sample.dispatch_ms);
            run.confirm_ms.push_back(sample.confirm_ms);
        }
        // The slot is given back before the next request of the solver could need it.
        EXPECT_TRUE(WaitForIdle(engine, std::chrono::seconds(5)))
            << "cancel " << index << ": the engine slot was not given back within 5 s";
    }
    run.after = engine.Stats();
    return run;
}

std::uint64_t Since(const std::uint64_t after, const std::uint64_t before) {
    return after >= before ? after - before : 0;
}

std::string SamplesText(const CancelRun& run) {
    std::string text = "valid=" + std::to_string(Since(run.after.stop_confirm_delays_ms_count,
                                                       run.before.stop_confirm_delays_ms_count));
    text += " carrying_theirs=" + std::to_string(run.with_timing);
    text += " searching_at_stop=" + std::to_string(run.searching_at_stop);
    text += " noResults=" + std::to_string(run.no_results);
    text += " withResults=" + std::to_string(run.cancelled - run.no_results);
    text += " excluded=" + std::to_string(Since(run.after.stop_samples_excluded, run.before.stop_samples_excluded));
    text += " cancel_timeouts=" + std::to_string(Since(run.after.cancel_timeouts, run.before.cancel_timeouts));
    text += " fault_restarts=" + std::to_string(Since(run.after.generation_faults, run.before.generation_faults));
    text += " | searched up to " + std::to_string(run.most_visits) + " visits when stopped";
    return text;
}

// Every case shares this fixture, so that the suite has one name for the acceptance command's -R filter and
// one engine start. The cases run in their definition order; the last one checks what the others left behind.
class KataGoLiveSmokeTest : public ::testing::Test {
protected:
    KataGoClient* engine_ = nullptr;

    void SetUp() override { AcquireEngine(engine_); }

    [[nodiscard]] KataGoClientStats Snapshot() const { return engine_->Stats(); }

    // One plain request. Every plain request of this suite goes through here, so that the last case can
    // check the client's request accounting against it.
    Reply Ask(const KataGoQuery& query, const char* what) {
        ++g_live.plain_requests;
        const Clock::time_point begun = Clock::now();
        Reply reply;
        reply.outcome = RunCoro(Analyze(*engine_, query));
        const std::string elapsed = MillisecondsText(Clock::now() - begun);
        if (reply.outcome.has_value()) {
            std::printf("  %-18s %7s ms  %s\n", query.query_id.c_str(), elapsed.c_str(),
                        AnswerText(reply.outcome.value()).c_str());
        } else {
            ADD_FAILURE() << what << " answered engine error "
                          << static_cast<int>(reply.outcome.error().code) << ": "
                          << reply.outcome.error().message;
            std::printf("  %-18s %7s ms  engine error %d: %s\n", query.query_id.c_str(), elapsed.c_str(),
                        static_cast<int>(reply.outcome.error().code), reply.outcome.error().message.c_str());
        }
        return reply;
    }
};

std::string BackendLine(const EngineManifest& manifest) {
    const EnginePlatform& platform = manifest.platform;
    std::string line = std::string("backend=") + BackendName(manifest.backend);
    line += " os=" + platform.os + " arch=" + platform.arch;
    line += " hardware=" + platform.hardware + " gpu=" + platform.gpu + " driver=" + platform.gpu_driver;
    line += " engine=" + manifest.engine_version + " model=" + manifest.model.name;
    line += " processes=" + std::to_string(manifest.analysis_config.engine_process_count);
    line += " max_in_flight=" + std::to_string(manifest.analysis_config.max_in_flight);
    return line;
}

// The id is passed by value: a reference would dangle once the coroutine outlives its call. The request is
// counted here because it does not go through Ask.
net::awaitable<Outcome> KomiQuery(KataGoClient& client, std::string id, const float komi, const Color defender) {
    ++g_live.plain_requests;
    KataGoQuery query = Opening(id, 100);
    query.calibrated_komi = komi;
    query.defender_color = defender;
    co_return co_await client.async_analyze(query, std::stop_source{}.get_token());
}

TEST_F(KataGoLiveSmokeTest, StartsFromTheFrozenManifest) {
    const EngineManifest& manifest = *g_live.manifest;
    const auto processes = static_cast<std::size_t>(manifest.analysis_config.engine_process_count);
    const KataGoClientStats stats = Snapshot();

    g_live.report.push_back(BackendLine(manifest));
    g_live.report.push_back(
        std::string("engine start-up (hashes, handshake") +
        (manifest.backend == EngineBackend::kTensorRT ? ", TensorRT warm-up" : "") + "): " +
        MillisecondsText(g_live.start_up) + " ms");

    // The handshake checked the version line and the locked config keys of every process before this case.
    EXPECT_EQ(stats.process_count, processes);
    EXPECT_EQ(engine_->ProcessIds().size(), processes);
    EXPECT_EQ(stats.generations_started, static_cast<std::uint64_t>(processes));
    EXPECT_EQ(stats.generation_faults, std::uint64_t{0});
    if (manifest.backend == EngineBackend::kTensorRT) {
        // Every process finishes a warm-up search before its first real request, so that the engine cache
        // is built: every latency figure of this suite is measured after the warm-up.
        EXPECT_EQ(stats.warmups_completed, static_cast<std::uint64_t>(processes));
    }

    const KataGoQuery query = FramedCorner("first", 100);
    const Reply result_reply = Ask(query, "the first query, on the framed corner");
    const KataGoResult* result = result_reply.result();
    ASSERT_NE(result, nullptr);
    ExpectAnswer(*result, query);
    // Every candidate lies in the corner: the background is alive, and a move on its eyes gains nothing.
    for (const MoveEvalInfo& info : result->move_infos) {
        const Coord coord = info.move.to_coord();
        EXPECT_TRUE(info.move.is_pass() || (coord.row >= 12 && coord.col >= 12))
            << "a move outside the corner: " << ToKataGoLocation(info.move);
    }
}

TEST_F(KataGoLiveSmokeTest, ChineseOgsDrawsNoSubstitutionWarning) {
    // The codec sends nothing but chinese-ogs and the frozen net supports it. A substitution warning would
    // void the query with kRulesOverridden and count here; an error line would fail the request.
    const KataGoClientStats before = Snapshot();
    const KataGoQuery query = FramedCorner("chinese-ogs", 10);
    const Reply result_reply = Ask(query, "a chinese-ogs query");
    const KataGoResult* result = result_reply.result();
    ASSERT_NE(result, nullptr);
    ExpectAnswer(*result, query);
    const KataGoClientStats after = Snapshot();
    EXPECT_EQ(after.rules_warnings, before.rules_warnings);
    EXPECT_EQ(after.rules_warnings, std::uint64_t{0});
    EXPECT_EQ(after.engine_errors_with_id, std::uint64_t{0});
    EXPECT_EQ(after.unattributed_errors, std::uint64_t{0});
}

TEST_F(KataGoLiveSmokeTest, KomiBoundsOfMinusAndPlus400AreAnswered) {
    // Both bounds of the protocol at once, which also sends two requests through the manifest's analysis
    // slots together. A komi of 400 points decides the game by itself: the side it favours wins for certain,
    // and its lead carries the komi.
    const std::vector<Outcome> outcomes = RunAll(2, [&](const std::size_t index) {
        return index == 0 ? KomiQuery(*engine_, "komi-minus-400", -400.0f, Color::kBlack)
                          : KomiQuery(*engine_, "komi-plus-400", 400.0f, Color::kWhite);
    });
    for (const Outcome& outcome : outcomes) {
        const KataGoResult* result = Answered(outcome, "a query at a komi bound");
        if (result == nullptr) {
            continue;
        }
        ExpectAnswer(*result, Opening("komi", 100));
        EXPECT_GT(result->root_winrate_defender, 0.99) << "the side the komi favours must win";
        EXPECT_GT(result->root_score_lead_defender, 300.0) << "the lead carries the komi";
    }
    const EngineAnalysisConfig& config = g_live.manifest->analysis_config;
    if (config.max_in_flight >= 2
        && static_cast<std::uint64_t>(config.engine_process_count) * config.max_analysis_threads >= 2) {
        // Both requests were searching at the same time.
        EXPECT_GE(Snapshot().in_flight_peak, std::size_t{2});
    }
}

TEST_F(KataGoLiveSmokeTest, AllowListsHoldForBothPlayersAlongTheVariation) {
    KataGoQuery query = Opening("allow-lists", 100);
    query.allow_moves_black = {Point(3, 15), Point(2, 16), Point(9, 9)};  // Q16, R17, K10
    query.allow_moves_white = {Point(3, 3), Point(2, 2), Point(9, 9)};    // D16, C17, K10
    const Reply result_reply = Ask(query, "a query with allow lists for both players");
    const KataGoResult* result = result_reply.result();
    ASSERT_NE(result, nullptr);
    ExpectAnswer(*result, query);

    // v1.18.2 restricts the search, so every variation stays inside both lists, not only the root moves.
    std::size_t white_points = 0;
    for (const MoveEvalInfo& info : result->move_infos) {
        EXPECT_TRUE(info.move.is_pass() || Contains(query.allow_moves_black, info.move))
            << "a root move outside black's list: " << ToKataGoLocation(info.move);
        for (std::size_t ply = 0; ply < info.pv.size(); ++ply) {
            const bool black = ply % 2 == 0;  // the variation starts with black's move
            const std::vector<MoveOrPass>& list = black ? query.allow_moves_black : query.allow_moves_white;
            EXPECT_TRUE(info.pv[ply].is_pass() || Contains(list, info.pv[ply]))
                << ToKataGoLocation(info.move) << ": ply " << ply << " is " << ToKataGoLocation(info.pv[ply]);
            white_points += (!black && !info.pv[ply].is_pass()) ? 1 : 0;
        }
    }
    // Both lists were in play: white answered on one of its own points somewhere.
    EXPECT_GT(white_points, std::size_t{0});
}

TEST_F(KataGoLiveSmokeTest, PassIsTheOnlyMoveWhenThePointIsNotLegal) {
    // White may play K10 only, and K10 is surrounded by black: a suicide under chinese-ogs. The engine
    // reports pass as white's move instead of dropping the query.
    KataGoQuery query;
    query.query_id = "forced-pass";
    for (const Coord& coord : {Coord{8, 9}, Coord{10, 9}, Coord{9, 8}, Coord{9, 10}}) {
        query.initial_framed_board.black_stones.set(coord);
    }
    query.initial_player = Color::kWhite;
    query.defender_color = Color::kWhite;
    query.calibrated_komi = 0.5f;
    query.max_visits = 100;
    query.allow_moves_white = {Point(9, 9)};
    query.allow_moves_black = {Point(3, 3)};
    const Reply result_reply = Ask(query, "a query whose only allowed point is a suicide");
    const KataGoResult* result = result_reply.result();
    ASSERT_NE(result, nullptr);
    EXPECT_FALSE(result->no_results);
    EXPECT_FALSE(result->was_cancelled);
    EXPECT_EQ(result->move_infos.size(), std::size_t{1});
    if (!result->move_infos.empty()) {
        EXPECT_TRUE(result->move_infos.front().move.is_pass());
        EXPECT_GE(result->move_infos.front().visits, 1u);
    }
}

TEST_F(KataGoLiveSmokeTest, NeutralDamePointIsReachedWhenEnabled) {
    // Two groups, each with a two-point eye space, and one point between them that touches both: a neutral
    // dame point. With the sente dame probe enabled the solver puts that point into both lists; with nothing
    // else to play here, the engine must search the point itself, not only pass.
    KataGoQuery query;
    query.query_id = "neutral-dame";
    for (const Coord& coord : {Coord{8, 8}, Coord{8, 9}, Coord{8, 10}, Coord{8, 11}, Coord{8, 12}, Coord{9, 8},
                               Coord{9, 11}, Coord{10, 8}, Coord{10, 9}, Coord{10, 10}, Coord{10, 11},
                               Coord{10, 12}}) {
        query.initial_framed_board.black_stones.set(coord);
    }
    for (const Coord& coord : {Coord{8, 13}, Coord{8, 14}, Coord{8, 15}, Coord{8, 16}, Coord{9, 13}, Coord{9, 16},
                               Coord{10, 13}, Coord{10, 14}, Coord{10, 15}, Coord{10, 16}}) {
        query.initial_framed_board.white_stones.set(coord);
    }
    query.initial_player = Color::kBlack;
    query.defender_color = Color::kBlack;
    query.calibrated_komi = 0.5f;
    query.max_visits = 100;
    const MoveOrPass dame = Point(9, 12);  // M10
    query.allow_moves_black = {dame};
    query.allow_moves_white = {dame};
    const Reply result_reply = Ask(query, "a query that allows only the neutral dame point");
    const KataGoResult* result = result_reply.result();
    ASSERT_NE(result, nullptr);
    EXPECT_FALSE(result->no_results);
    for (const MoveEvalInfo& info : result->move_infos) {
        EXPECT_TRUE(info.move == dame || info.move.is_pass()) << ToKataGoLocation(info.move);
    }
    const auto found = std::find_if(result->move_infos.begin(), result->move_infos.end(),
                                    [&](const MoveEvalInfo& info) { return info.move == dame; });
    ASSERT_NE(found, result->move_infos.end()) << "the engine did not search the dame point";
    EXPECT_GE(found->visits, 1u);
}

TEST_F(KataGoLiveSmokeTest, FollowUpReadsTheNewRoot) {
    // The solver's follow-up to a candidate m: the same framed board, moves = [m], the probe's budget. The
    // package then describes the opponent's answers, so the visits bound to (m, probe) must come from the
    // root of the new position, not from a candidate of either package.
    const KataGoQuery base_query = FramedCorner("follow-up-base", 200);
    const Reply base_reply = Ask(base_query, "the base query");
    const KataGoResult* base = base_reply.result();
    ASSERT_NE(base, nullptr);
    ExpectAnswer(*base, base_query);
    ASSERT_FALSE(base->move_infos.empty());
    const MoveOrPass played = base->move_infos.front().move;

    KataGoQuery follow_query = FramedCorner("follow-up", 400, {ColoredMove{Color::kBlack, played}});
    const Reply follow_reply = Ask(follow_query, "the follow-up query");
    const KataGoResult* follow = follow_reply.result();
    ASSERT_NE(follow, nullptr);
    ExpectAnswer(*follow, follow_query);
    ExpectOwnership(follow->root_ownership_defender, "the follow-up's root ownership");

    // root_visits is the new root's own count: it reached this query's budget, which is above everything the
    // base search counted, and it is above every answer's visits. The base's root visits or the best answer's
    // visits would fail both.
    EXPECT_GE(follow->root_visits, follow_query.max_visits);
    EXPECT_LT(base->root_visits, follow_query.max_visits);
    std::uint32_t most_visited = 0;
    for (const MoveEvalInfo& info : follow->move_infos) {
        most_visited = std::max(most_visited, info.visits);
        // And the answers are moves of the new position: the move just played is no longer on the board.
        if (!played.is_pass()) {
            EXPECT_NE(info.move, played) << "the follow-up offers the move that was just played";
        }
        EXPECT_FALSE(follow_query.initial_framed_board.black_stones.test(info.move.index))
            << "an answer on a black stone: " << ToKataGoLocation(info.move);
        EXPECT_FALSE(follow_query.initial_framed_board.white_stones.test(info.move.index))
            << "an answer on a white stone: " << ToKataGoLocation(info.move);
    }
    EXPECT_GT(follow->root_visits, most_visited);
}

TEST_F(KataGoLiveSmokeTest, ActiveCancelsAreConfirmedOnceAndFreeTheSlot) {
    constexpr std::uint64_t hundred = static_cast<std::uint64_t>(kCancels);
    // ---- the gated run: a framed corner, the shape of the solver's own queries ----------------------------
    const CancelRun framed =
        RunCancels(*engine_, [] { return FramedCorner("cancel-framed", kCancelBudget); }, kDwell);
    EXPECT_EQ(framed.answered, kCancels);
    EXPECT_EQ(framed.cancelled, kCancels);
    EXPECT_EQ(framed.searching_at_stop, kCancels) << "every request was searching when it was stopped";
    // One ending per request: one cancellation counted, one terminate echoed, one dispatch and one
    // confirmation timed, and nothing else settled, failed, timed out or was dropped.
    EXPECT_EQ(Since(framed.after.requests_completed, framed.before.requests_completed), hundred);
    EXPECT_EQ(Since(framed.after.requests_cancelled, framed.before.requests_cancelled), hundred);
    EXPECT_EQ(Since(framed.after.control_echoes, framed.before.control_echoes), hundred);
    EXPECT_EQ(Since(framed.after.dispatch_delays_ms_count, framed.before.dispatch_delays_ms_count), hundred);
    EXPECT_EQ(Since(framed.after.stop_confirm_delays_ms_count, framed.before.stop_confirm_delays_ms_count), hundred);
    // ... and every one of them was handed over to a caller that resumed with it.
    EXPECT_EQ(Since(framed.after.stop_handover_delays_ms_count, framed.before.stop_handover_delays_ms_count), hundred);
    EXPECT_EQ(Since(framed.after.stop_to_caller_delays_ms_count, framed.before.stop_to_caller_delays_ms_count),
              hundred);
    EXPECT_EQ(Since(framed.after.requests_failed, framed.before.requests_failed), std::uint64_t{0});
    EXPECT_EQ(Since(framed.after.requests_abandoned, framed.before.requests_abandoned), std::uint64_t{0});
    EXPECT_EQ(Since(framed.after.stop_samples_excluded, framed.before.stop_samples_excluded), std::uint64_t{0});
    EXPECT_EQ(Since(framed.after.cancel_timeouts, framed.before.cancel_timeouts), std::uint64_t{0});
    EXPECT_EQ(Since(framed.after.stale_lines_dropped, framed.before.stale_lines_dropped), std::uint64_t{0});
    EXPECT_EQ(Since(framed.after.drained_packages_discarded, framed.before.drained_packages_discarded),
              std::uint64_t{0});
    EXPECT_EQ(Since(framed.after.generation_faults, framed.before.generation_faults), std::uint64_t{0});
    EXPECT_EQ(Since(framed.after.generations_started, framed.before.generations_started), std::uint64_t{0});
    EXPECT_EQ(framed.after.queue_peak, framed.before.queue_peak);
    EXPECT_EQ(framed.after.in_flight, std::size_t{0});
    EXPECT_EQ(framed.after.queued, std::size_t{0});
    EXPECT_EQ(framed.after.process_count, framed.before.process_count);

    // Each request carried its own two latencies, and those are the very samples the client counted: as many
    // of them as the aggregate's, the same largest, and the same 95th percentile, digit for digit.
    EXPECT_EQ(framed.with_timing, kCancels);
    ASSERT_EQ(framed.dispatch_ms.size(), kCancels);
    ASSERT_EQ(framed.confirm_ms.size(), kCancels);
    EXPECT_EQ(*std::max_element(framed.dispatch_ms.begin(), framed.dispatch_ms.end()),
              framed.after.dispatch_delays_ms_max);
    EXPECT_EQ(*std::max_element(framed.confirm_ms.begin(), framed.confirm_ms.end()),
              framed.after.stop_confirm_delays_ms_max);
    EXPECT_EQ(Percentile(framed.confirm_ms, 0.95), framed.after.stop_confirm_delays_ms_p95);

    // The gates of the design document. The client keeps its samples for its whole life, and no request was
    // stopped before this run, so its figures are this run's own.
    const bool dispatch_within_gate = framed.after.dispatch_delays_ms_max < kDispatchGateMs;
    const bool confirm_within_gate = framed.after.stop_confirm_delays_ms_p95 < kStopConfirmGateP95Ms;
    EXPECT_TRUE(dispatch_within_gate) << "dispatch latency gate: request_stop() to terminate in stdin below "
                                      << kDispatchGateMs << " ms for every sample, largest "
                                      << Decimals(framed.after.dispatch_delays_ms_max);
    EXPECT_TRUE(confirm_within_gate) << "stop confirmation gate: terminate written to the final package P95 below "
                                     << kStopConfirmGateP95Ms << " ms, P95 "
                                     << Decimals(framed.after.stop_confirm_delays_ms_p95);

    std::string row = "cancels, framed corner (gated): " + SamplesText(framed);
    row += " | final package up to " + std::to_string(framed.most_moves) + " moves";
    row += " | dispatch ms p95=" + Decimals(framed.after.dispatch_delays_ms_p95) + " max=" +
           Decimals(framed.after.dispatch_delays_ms_max);
    row += " | stop-confirm ms p95=" + Decimals(framed.after.stop_confirm_delays_ms_p95) + " max=" +
           Decimals(framed.after.stop_confirm_delays_ms_max);
    row += dispatch_within_gate && confirm_within_gate ? " | gates passed" : " | GATES FAILED";
    g_live.report.push_back(row);
    std::printf("%s\n", row.c_str());

    // The same requests, timed at three moments and differenced per request before the P95 of each segment is
    // taken: the terminate written and the final package read (the client's two samples of the stop, on the
    // engine thread), and this caller resuming (the client, at the moment its coroutine resumes). The last
    // figure is this test's own, from request_stop() to the line after the wait, so that it can be compared
    // with the sum of dispatch and the two segments instead of being taken on trust.
    row = "  stop timing of the same " + std::to_string(kCancels) + " requests, differences per request:";
    row += " terminate written -> line read ms p95=" + Decimals(framed.after.stop_confirm_delays_ms_p95) + " max="
           + Decimals(framed.after.stop_confirm_delays_ms_max);
    row += " | line read -> caller resumed ms p95=" + Decimals(framed.after.stop_handover_delays_ms_p95) + " max="
           + Decimals(framed.after.stop_handover_delays_ms_max);
    row += " | terminate written -> caller resumed ms p95=" + Decimals(framed.after.stop_to_caller_delays_ms_p95)
           + " max=" + Decimals(framed.after.stop_to_caller_delays_ms_max);
    row += " | request_stop -> caller resumed ms (measured here) p50=" + Decimals(Percentile(framed.stop_to_done_ms, 0.5))
           + " p95=" + Decimals(Percentile(framed.stop_to_done_ms, 0.95)) + " max="
           + Decimals(Percentile(framed.stop_to_done_ms, 1.0));
    g_live.report.push_back(row);
    std::printf("%s\n", row.c_str());

    // The engine is none the worse: a plain request answers again.
    const KataGoQuery after_query = FramedCorner("after-cancels", 100);
    const Reply after_reply = Ask(after_query, "the query after the cancels");
    const KataGoResult* after = after_reply.result();
    ASSERT_NE(after, nullptr);
    ExpectAnswer(*after, after_query);

    // ---- for the record: the same hundred cancels on a wide-open root -----------------------------------
    // A stop is confirmed once the search has left the neural-net evaluation in flight and the engine has
    // written the final package of whatever it has searched so far. The first part does not depend on the
    // position; the second grows with the candidates to report, and a wide-open root has hundreds of them.
    // The gate stays the design document's, and a backend that misses it on the framed position misses it;
    // this run only records what a root with ten times the candidates costs next to it. (The client's figures
    // are cumulative from here on, so this run's stop-to-resume times are measured here, from request_stop()
    // to this caller resuming.)
    const CancelRun wide = RunCancels(*engine_, [] { return Opening("cancel-wide", kCancelBudget); }, kDwell);
    EXPECT_EQ(wide.answered, kCancels);
    EXPECT_EQ(wide.cancelled, kCancels);
    EXPECT_EQ(Since(wide.after.requests_cancelled, wide.before.requests_cancelled), hundred);
    EXPECT_EQ(Since(wide.after.dispatch_delays_ms_count, wide.before.dispatch_delays_ms_count), hundred);
    EXPECT_EQ(Since(wide.after.stop_confirm_delays_ms_count, wide.before.stop_confirm_delays_ms_count), hundred);
    EXPECT_EQ(wide.with_timing, kCancels);
    EXPECT_EQ(Since(wide.after.requests_failed, wide.before.requests_failed), std::uint64_t{0});
    EXPECT_EQ(Since(wide.after.stop_samples_excluded, wide.before.stop_samples_excluded), std::uint64_t{0});
    EXPECT_EQ(Since(wide.after.cancel_timeouts, wide.before.cancel_timeouts), std::uint64_t{0});
    EXPECT_EQ(Since(wide.after.generation_faults, wide.before.generation_faults), std::uint64_t{0});
    EXPECT_EQ(wide.after.in_flight, std::size_t{0});
    // Dispatch does not depend on the package: the client's largest sample of both runs still is within the gate.
    const bool wide_dispatch_within_gate = wide.after.dispatch_delays_ms_max < kDispatchGateMs;
    EXPECT_TRUE(wide_dispatch_within_gate) << "dispatch latency gate over both runs, largest "
                                           << Decimals(wide.after.dispatch_delays_ms_max);
    // The client's figures now cover both runs, and so do the latencies the results of both runs carried.
    std::vector<double> both_dispatch = framed.dispatch_ms;
    std::vector<double> both_confirm = framed.confirm_ms;
    both_dispatch.insert(both_dispatch.end(), wide.dispatch_ms.begin(), wide.dispatch_ms.end());
    both_confirm.insert(both_confirm.end(), wide.confirm_ms.begin(), wide.confirm_ms.end());
    EXPECT_EQ(*std::max_element(both_dispatch.begin(), both_dispatch.end()), wide.after.dispatch_delays_ms_max);
    EXPECT_EQ(*std::max_element(both_confirm.begin(), both_confirm.end()), wide.after.stop_confirm_delays_ms_max);
    EXPECT_EQ(Percentile(both_confirm, 0.95), wide.after.stop_confirm_delays_ms_p95);

    row = "cancels, wide-open root (recorded, not gated): " + SamplesText(wide);
    row += " | final package up to " + std::to_string(wide.most_moves) + " moves";
    row += " | stop-to-resume ms (request_stop to caller resumed, measured here) p50=" +
           Decimals(Percentile(wide.stop_to_done_ms, 0.5)) + " p95=" +
           Decimals(Percentile(wide.stop_to_done_ms, 0.95)) + " max=" +
           Decimals(Percentile(wide.stop_to_done_ms, 1.0));
    row += wide_dispatch_within_gate ? " | dispatch gate passed" : " | DISPATCH GATE FAILED";
    g_live.report.push_back(row);
    std::printf("%s\n", row.c_str());
}

TEST_F(KataGoLiveSmokeTest, LeavesTheEngineHealthy) {
    // Runs last, in definition order: what every case before it left behind.
    const auto processes = static_cast<std::uint64_t>(g_live.manifest->analysis_config.engine_process_count);
    const KataGoClientStats stats = Snapshot();
    // Each plain request ended once, and so did each of the two hundred stopped ones.
    const std::uint64_t stopped = 2 * static_cast<std::uint64_t>(kCancels);
    EXPECT_EQ(stats.requests_completed, g_live.plain_requests + stopped);
    EXPECT_EQ(stats.requests_cancelled, stopped);
    EXPECT_EQ(stats.requests_failed, std::uint64_t{0});
    EXPECT_EQ(stats.requests_refused, std::uint64_t{0});
    EXPECT_EQ(stats.backpressure_rejections, std::uint64_t{0});
    EXPECT_EQ(stats.queue_timeouts, std::uint64_t{0});
    EXPECT_EQ(stats.requests_abandoned, std::uint64_t{0});
    EXPECT_EQ(stats.engine_errors_with_id, std::uint64_t{0});
    EXPECT_EQ(stats.unattributed_errors, std::uint64_t{0});
    EXPECT_EQ(stats.rules_warnings, std::uint64_t{0});
    EXPECT_EQ(stats.drained_packages_discarded, std::uint64_t{0});
    EXPECT_EQ(stats.stale_lines_dropped, std::uint64_t{0});
    EXPECT_EQ(stats.interim_reports, std::uint64_t{0});
    EXPECT_EQ(stats.cancel_timeouts, std::uint64_t{0});
    EXPECT_EQ(stats.generation_faults, std::uint64_t{0});
    EXPECT_EQ(stats.generations_started, processes);  // no engine was ever replaced
    EXPECT_EQ(stats.process_count, static_cast<std::size_t>(processes));
    EXPECT_EQ(stats.in_flight, std::size_t{0});
    EXPECT_EQ(stats.queued, std::size_t{0});
    // And it still answers.
    const KataGoQuery query = FramedCorner("last", 10);
    const Reply result_reply = Ask(query, "the last query");
    const KataGoResult* result = result_reply.result();
    ASSERT_NE(result, nullptr);
    ExpectAnswer(*result, query);
}

} // namespace

int main(int argc, char** argv) {
    // Unbuffered output, so that nothing is lost if the process is ended by a watchdog.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef _DEBUG
    // Debug-run-time reports (assertions, checked iterators) go to stderr, not to a dialog nobody sees.
    for (const int kind : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
        _CrtSetReportMode(kind, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(kind, _CRTDBG_FILE_STDERR);
    }
#endif
    std::set_terminate([] {
        std::fprintf(stderr, "\n*** std::terminate: the process ends here ***\n");
        if (const std::exception_ptr pending = std::current_exception()) {
            std::fprintf(stderr, "%s\n", ExceptionText(pending).c_str());
        } else {
            std::fprintf(stderr, "no exception in flight\n");
        }
        std::fflush(stderr);
        std::_Exit(3);
    });
    ::testing::InitGoogleTest(&argc, argv);
    const int result = RUN_ALL_TESTS();
    if (!g_live.report.empty()) {
        std::printf("\n===== KataGoLiveSmokeTest: measured on this backend =====\n");
        for (const std::string& line : g_live.report) {
            std::printf("%s\n", line.c_str());
        }
        std::printf("=====\n");
    }
    if (g_live.client != nullptr) {
        const Clock::time_point begun = Clock::now();
        g_live.client.reset();
        std::printf("engine shut down in %s ms\n", MillisecondsText(Clock::now() - begun).c_str());
    }
    return result;
}
