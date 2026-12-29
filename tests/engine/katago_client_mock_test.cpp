// Tests of the KataGo daemon-pool client against a mock engine. The executable plays four roles, chosen by
// its first argument:
//   (none)                                        the gtest program
//   --mock-engine <scenario.json> <log.jsonl>     the mock engine: it speaks the v1.18.2 analysis protocol
//                                                  the way the scenario file says and notes what it saw
//   --mock-late-writer <ms> <line-file> <log>     a helper the mock starts before it crashes: holds the
//                                                  stdout it inherited open, then writes one late line
//   --orphan-host <scenario> <ready> <log>        a host that owns a client and is killed by the test
//                                                  (Windows Job Object / Linux PR_SET_PDEATHSIG must reap the engine)
//
// The mock's log has one JSON object per line: {"t", "pid", "event", "kind", "id"}.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <functional>
#include <iostream>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/process/v2/stdio.hpp>
#include <nlohmann/json.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32
#include <windows.h>
#ifdef _DEBUG
#include <crtdbg.h>
#endif
#include <process.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#endif

#include "engine/cancel_timing.hpp"
#include "engine/katago_client.hpp"

namespace {

namespace net = boost::asio;
namespace process = boost::process::v2;
using json = nlohmann::json;
using namespace tsumego::v1;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;


// Any one coroutine of a test must finish within this; a process that is stuck past the hard limit is ended,
// so a hang shows up as a failure instead of blocking the test run.
constexpr std::chrono::milliseconds kLimit{30'000};
constexpr std::chrono::milliseconds kHardLimit{45'000};
constexpr std::chrono::milliseconds kWait{15'000};
// The suite's own limit. A hung engine launch leaves an engine thread that cannot be joined, which no case
// can end from inside, so a run of this process is ended in main instead of waiting forever.
constexpr std::chrono::seconds kSuiteLimit{300};

std::filesystem::path g_self;  // this executable, as the mock engine and the orphan host

std::uint64_t CurrentProcessId() {
#ifdef _WIN32
    return static_cast<std::uint64_t>(_getpid());
#else
    return static_cast<std::uint64_t>(getpid());
#endif
}

// ---- the log every mock instance writes -------------------------------------------------------------------------

// One whole line at a time, as one write: the test follows the log while the mock runs, and reads it after
// a crash. The test creates the file empty; every mock then appends, so that an engine that replaces a
// crashed one keeps its predecessor's record. The append is the system's own, not a seek followed by a
// write: two engines share one log without overwriting each other's lines.
class Log {
public:
    explicit Log(const std::filesystem::path& path) {
#ifdef _WIN32
        handle_ = ::CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        const bool opened = handle_ != INVALID_HANDLE_VALUE;
#else
        descriptor_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        const bool opened = descriptor_ >= 0;
#endif
        if (!opened) {
            std::_Exit(71);
        }
        Write("open");
    }

    ~Log() {
#ifdef _WIN32
        ::CloseHandle(handle_);
#else
        ::close(descriptor_);
#endif
    }

    Log(const Log&) = delete;
    Log& operator=(const Log&) = delete;

    void Write(const std::string_view event, const std::string_view kind = {}, const std::string_view id = {}) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start_).count();
        const std::string line =
            json{{"t", ms}, {"pid", CurrentProcessId()}, {"event", event}, {"kind", kind}, {"id", id}}.dump() + "\n";
#ifdef _WIN32
        DWORD written = 0;
        (void)::WriteFile(handle_, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
#else
        const ssize_t written = ::write(descriptor_, line.data(), line.size());
        (void)written;  // the log is for the test to read; a lost line costs a diagnosis, never a result
#endif
    }

private:
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int descriptor_ = -1;
#endif
    std::mutex mutex_;
    Clock::time_point start_ = Clock::now();
};

struct LogEvent {
    std::int64_t t = 0;
    std::uint64_t pid = 0;
    std::string event;
    std::string kind;
    std::string id;
};

std::vector<LogEvent> ReadLog(const std::filesystem::path& path) {
    std::vector<LogEvent> events;
    std::ifstream file(path, std::ios::binary);
    std::string line;
    while (std::getline(file, line)) {
        const json entry = json::parse(line, nullptr, false);
        if (entry.is_discarded()) {
            continue;  // empty, or still being written
        }
        LogEvent& event = events.emplace_back();
        event.t = entry.value("t", static_cast<std::int64_t>(0));
        event.pid = entry.value("pid", static_cast<std::uint64_t>(0));
        event.event = entry.value("event", std::string());
        event.kind = entry.value("kind", std::string());
        event.id = entry.value("id", std::string());
    }
    return events;
}

bool ProcessAlive(const std::uint64_t pid) {
#ifdef _WIN32
    const HANDLE process = ::OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) {
        return false;
    }
    const DWORD state = ::WaitForSingleObject(process, 0);
    ::CloseHandle(process);
    return state == WAIT_TIMEOUT;
#else
    return ::kill(static_cast<pid_t>(pid), 0) == 0;
#endif
}

bool WaitForExit(const std::uint64_t pid, const std::chrono::milliseconds limit) {
    const Clock::time_point deadline = Clock::now() + limit;
    while (ProcessAlive(pid)) {
        if (Clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

// Ends a test process whose coroutine machinery is stuck; plain output, then no unwinding at all.
[[noreturn]] void EndStuckProcess(const char* where) {
    std::fprintf(stderr, "\n*** %s: a coroutine did not stop within the hard limit; ending the process ***\n",
                 where);
    std::fflush(stderr);
    std::_Exit(99);
}

// ---- the mock engine --------------------------------------------------------------------------------------------

// What the mock writes on stdout goes out one whole line at a time, from one thread at a time.
class Output {
public:
    void Line(const std::string& line) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::fwrite(line.data(), 1, line.size(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
    }

private:
    std::mutex mutex_;
};

// A rule is chosen by the caller's query id, which follows ":" in the request's wire id: the first rule
// whose `match` is a prefix of it. A rule therefore catches every query whose id starts with `match`:
// "hold" catches "hold0", while "held" does not catch "after-held".
struct MockRule {
    std::string match;
    std::optional<std::string> wire_prefix;    // the rule catches only wire ids that start with this ("a1-":
                                                // the first generation of an engine, which a restart replaces)
    std::optional<std::int64_t> final_delay_ms;  // -1: the query is held until it is terminated
    std::optional<std::int64_t> visits;          // of the final package; default: the request's maxVisits
    bool interim_first = false;                  // an interim report goes out before the final package
    bool wrong_turn_first = false;               // a final package with a wrong turnNumber goes out first
    std::optional<std::string> rules_warning;    // the rule set the warning says the engine uses instead
    std::optional<std::string> error;            // an error carrying the request's id
    std::string error_field = "komi";
    std::optional<std::string> error_without_id;  // sent as soon as the request arrives
    bool crash = false;                          // the process exits as soon as the request arrives
    int crash_code = 7;
    std::int64_t flood = 0;                      // lines with unknown ids written before the crash
    std::int64_t late_after_crash_ms = -1;       // a final package a helper writes this long after the crash
    bool ignore_terminate = false;
    std::optional<std::int64_t> terminate_final_delay_ms;
    std::optional<bool> terminated_no_results;
};

struct MockScenario {
    std::string version = "1.18.2";  // of the banner; "" prints no version line
    bool ready = true;               // false: the ready line never comes
    std::vector<std::string> config;
    bool crash_on_start = false;
    std::int64_t default_final_delay_ms = 0;
    bool terminated_no_results = true;
    std::vector<MockRule> rules;

    static MockScenario Load(const std::filesystem::path& path);
};

template <typename T>
std::optional<T> Field(const json& entry, const char* key) {
    const auto found = entry.find(key);
    return found == entry.end() ? std::nullopt : std::optional<T>(found->get<T>());
}

MockScenario MockScenario::Load(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    json document;
    file >> document;
    MockScenario scenario;
    scenario.version = document.value("version", std::string("1.18.2"));
    scenario.ready = document.value("ready", true);
    scenario.config = document.value("config", std::vector<std::string>{
        "reportAnalysisWinratesAs = BLACK",
        "ignorePreRootHistory = false",
        "ignoreAllHistory = false",
        "numAnalysisThreads = 2",
    });
    scenario.crash_on_start = document.value("crash_on_start", false);
    scenario.default_final_delay_ms = document.value("default_final_delay_ms", static_cast<std::int64_t>(0));
    scenario.terminated_no_results = document.value("terminated_no_results", true);
    for (const json& entry : document.value("rules", json::array())) {
        MockRule rule;
        rule.match = entry.at("match").get<std::string>();
        rule.wire_prefix = Field<std::string>(entry, "wire_prefix");
        rule.final_delay_ms = Field<std::int64_t>(entry, "final_delay_ms");
        rule.visits = Field<std::int64_t>(entry, "visits");
        rule.interim_first = entry.value("interim_first", false);
        rule.wrong_turn_first = entry.value("wrong_turn_first", false);
        rule.rules_warning = Field<std::string>(entry, "rules_warning");
        rule.error = Field<std::string>(entry, "error");
        rule.error_field = entry.value("error_field", std::string("komi"));
        rule.error_without_id = Field<std::string>(entry, "error_without_id");
        rule.crash = entry.value("crash", false);
        rule.crash_code = entry.value("crash_code", 7);
        rule.flood = entry.value("flood", static_cast<std::int64_t>(0));
        rule.late_after_crash_ms = entry.value("late_after_crash_ms", static_cast<std::int64_t>(-1));
        rule.ignore_terminate = entry.value("ignore_terminate", false);
        rule.terminate_final_delay_ms = Field<std::int64_t>(entry, "terminate_final_delay_ms");
        rule.terminated_no_results = Field<bool>(entry, "terminated_no_results");
        scenario.rules.push_back(std::move(rule));
    }
    return scenario;
}

json Tensor(const double value) {
    json values = json::array();
    for (int index = 0; index < 361; ++index) {
        values.push_back(index == 0 ? value : 0.0);
    }
    return values;
}

// Everything a package of the mock says about a query.
struct MockQuery {
    std::string id;
    std::int64_t visits = 0;
    std::int64_t turn = 0;
    double winrate = 0.6;  // BLACK's point of view, as the engine reports
    double lead = 0.0;
    bool ownership = true;
    bool moves_ownership = true;
    const MockRule* rule = nullptr;  // null: the scenario's defaults
    bool terminated = false;
    bool ignore_terminate = false;
    bool finished = false;
    std::optional<Clock::time_point> due;  // of the final package
};

std::string FinalPackage(const MockQuery& query, const bool no_results, const bool interim) {
    json package;
    package["id"] = query.id;
    package["isDuringSearch"] = interim;
    package["turnNumber"] = query.turn;
    if (no_results) {
        package["noResults"] = true;
        return package.dump();
    }
    const std::int64_t visits = interim ? 1 : query.visits;
    json move = {{"move", "pass"},
                 {"visits", std::max<std::int64_t>(visits - 1, 0)},
                 {"winrate", query.winrate},
                 {"scoreLead", query.lead},
                 {"prior", 0.5},
                 {"order", 0},
                 {"pv", json::array({"pass"})}};
    if (query.moves_ownership) {
        move["ownership"] = Tensor(0.1);
    }
    package["moveInfos"] = json::array({move});
    if (query.ownership) {
        package["ownership"] = Tensor(0.25);
    }
    package["rootInfo"] = {{"currentPlayer", "B"},
                           {"scoreLead", query.lead},
                           {"scoreStdev", 0.0},
                           {"visits", visits},
                           {"winrate", query.winrate}};
    return package.dump();
}

class MockEngine {
public:
    MockEngine(const MockScenario& scenario, Log& log, Output& output, std::filesystem::path log_path)
        : scenario_(scenario), log_(log), output_(output), log_path_(std::move(log_path)) {}

    // Everything a line from the client makes the mock do at once; what is delayed is left to Tick().
    void Accept(const std::string& line) {
        const json request = json::parse(line, nullptr, false);
        if (request.is_discarded() || !request.is_object() || !request.contains("action")) {
            AcceptAnalysis(request.is_discarded() ? json::object() : request);
            return;
        }
        AcceptControl(request, line);
    }

    // The scheduler thread: writes what has become due.
    void Tick() {
        const Clock::time_point now = Clock::now();
        std::vector<Pending> ready;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (std::size_t index = 0; index < pending_.size();) {
                if (pending_[index].at <= now) {
                    ready.push_back(std::move(pending_[index]));
                    pending_.erase(pending_.begin() + static_cast<std::ptrdiff_t>(index));
                } else {
                    ++index;
                }
            }
            for (MockQuery& query : queries_) {
                if (!query.finished && query.due.has_value() && *query.due <= now) {
                    query.finished = true;
                    ready.push_back(Pending{*query.due, FinalPackage(query, false, false), "final", query.id});
                }
            }
            std::erase_if(queries_, [](const MockQuery& query) { return query.finished; });
        }
        for (const Pending& item : ready) {
            output_.Line(item.line);
            log_.Write("send", item.kind, item.id);
        }
    }

private:
    struct Pending {
        Clock::time_point at;
        std::string line;
        std::string kind;
        std::string id;
    };

    const MockRule* Find(const std::string& id) const {
        // The wire id is "<letter><generation>-<sequence>:<the caller's query id>".
        const std::size_t separator = id.find(':');
        const std::string caller = separator == std::string::npos ? id : id.substr(separator + 1);
        for (const MockRule& rule : scenario_.rules) {
            if (rule.match.empty() || !caller.starts_with(rule.match)) {
                continue;
            }
            if (rule.wire_prefix.has_value() && !id.starts_with(*rule.wire_prefix)) {
                continue;
            }
            return &rule;
        }
        return nullptr;
    }

    static const MockRule& Defaults() {
        static const MockRule defaults;
        return defaults;
    }

    static const MockRule& Rule(const MockQuery& query) {
        return query.rule != nullptr ? *query.rule : Defaults();
    }

    void AcceptAnalysis(const json& request) {
        if (!request.contains("id")) {
            output_.Line(R"({"error":"Line was not valid JSON"})");
            log_.Write("send", "error-without-id");
            return;
        }
        MockQuery query;
        query.id = request.at("id").get<std::string>();
        query.visits = request.value("maxVisits", static_cast<std::int64_t>(100));
        query.lead = request.value("komi", 0.0);
        query.ownership = request.value("includeOwnership", true);
        query.moves_ownership = request.value("includeMovesOwnership", true);
        query.turn = static_cast<std::int64_t>(request.value("moves", json::array()).size());
        query.rule = Find(query.id);
        const MockRule& rule = Rule(query);
        log_.Write("recv", "request", query.id);
        if (rule.visits.has_value()) {
            query.visits = *rule.visits;
        }
        if (rule.error_without_id.has_value()) {
            output_.Line(json{{"error", *rule.error_without_id}}.dump());
            log_.Write("send", "error-without-id");
            return;
        }
        if (rule.rules_warning.has_value()) {
            // The text of KataGo's own warning, whose " using <rules> instead" names the substitute.
            output_.Line(json{{"field", "rules"},
                              {"id", query.id},
                              {"warning", "Rules chinese-ogs not supported by neural net, using "
                                          + *rule.rules_warning + " instead"}}
                             .dump());
            log_.Write("send", "warning", query.id);
        }
        if (rule.interim_first) {
            output_.Line(FinalPackage(query, false, true));
            log_.Write("send", "interim", query.id);
        }
        if (rule.wrong_turn_first) {
            MockQuery wrong = query;
            wrong.turn += 1;
            output_.Line(FinalPackage(wrong, false, false));
            log_.Write("send", "stale", query.id);
        }
        if (rule.error.has_value()) {
            output_.Line(json{{"id", query.id}, {"field", rule.error_field}, {"error", *rule.error}}.dump());
            log_.Write("send", "error", query.id);
            return;
        }
        const std::int64_t delay = rule.final_delay_ms.value_or(scenario_.default_final_delay_ms);
        if (delay >= 0) {
            query.due = Clock::now() + std::chrono::milliseconds(delay);
        }
        query.ignore_terminate = rule.ignore_terminate;
        if (rule.crash) {
            Crash(query, rule);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        queries_.push_back(std::move(query));
    }

    void AcceptControl(const json& request, const std::string& line) {
        const std::string action = request.at("action").get<std::string>();
        const std::string id = request.at("id").get<std::string>();
        if (action != "terminate") {
            // clear_cache and anything else: the receipt alone, like the engine echoes the control request.
            log_.Write("recv", action, id);
            std::lock_guard<std::mutex> lock(mutex_);
            pending_.push_back(Pending{Clock::now(), line, "echo", id});
            return;
        }
        const std::string target_id = request.at("terminateId").get<std::string>();
        log_.Write("recv", "terminate", target_id);
        std::lock_guard<std::mutex> lock(mutex_);
        MockQuery* target = nullptr;
        for (MockQuery& query : queries_) {
            if (query.id == target_id && !query.finished) {
                target = &query;
            }
        }
        if (target == nullptr || target->terminated) {
            return;  // already answered, or a terminate that came twice
        }
        target->terminated = true;
        pending_.push_back(Pending{Clock::now(), line, "echo", id});  // the control request, echoed verbatim
        if (target->ignore_terminate) {
            return;
        }
        target->due.reset();
        const MockRule& rule = Rule(*target);
        const std::int64_t delay = rule.terminate_final_delay_ms.value_or(0);
        const bool no_results = rule.terminated_no_results.value_or(scenario_.terminated_no_results);
        const Clock::time_point at = Clock::now() + std::chrono::milliseconds(delay);
        pending_.push_back(Pending{at, FinalPackage(*target, no_results, false), no_results ? "noResults" : "final",
                                   target->id});
    }

    // Ends the process as if the engine had crashed, after what the rule wants written first.
    void Crash(const MockQuery& query, const MockRule& rule) {
        for (std::int64_t index = 0; index < rule.flood; ++index) {
            MockQuery stale = query;
            stale.id = "a0-" + std::to_string(index) + ":stale";
            stale.visits = 1;
            output_.Line(FinalPackage(stale, false, false));
        }
        if (rule.late_after_crash_ms >= 0) {
            // The helper keeps this process's stdout open and writes the query's final package once this
            // process is gone. The line travels in a file: it is JSON, full of quotes.
            const std::filesystem::path line_file = log_path_.string() + ".late";
            {
                std::ofstream file(line_file, std::ios::binary);
                file << FinalPackage(query, false, false) << "\n";
            }
            net::io_context io;
            process::process helper(
                io, process::filesystem::path(g_self.native()),
                std::vector<std::string>{"--mock-late-writer", std::to_string(rule.late_after_crash_ms),
                                         line_file.string(), log_path_.string()},
                process::process_stdio{nullptr, {}, {}});
            // It must outlive this process: Boost.Process terminates a process when its object goes away
            // without a detach.
            (void)helper.detach();
            log_.Write("spawned", "late-writer", query.id);
        }
        std::fflush(stdout);
        log_.Write("exit", "crash", query.id);
        std::_Exit(rule.crash_code);
    }

    const MockScenario& scenario_;
    Log& log_;
    Output& output_;
    std::filesystem::path log_path_;
    std::mutex mutex_;             // queries_ and pending_: the reader and the scheduler share them
    std::vector<MockQuery> queries_;
    std::vector<Pending> pending_;
};

int MockMain(const std::filesystem::path& scenario_path, const std::filesystem::path& log_path) {
    Log log(log_path);
    const MockScenario scenario = MockScenario::Load(scenario_path);
    if (scenario.crash_on_start) {
        log.Write("exit", "crash-on-start");
        std::_Exit(3);
    }
    // The banner of the real engine: every stderr line carries a timestamp prefix.
    const std::string prefix = "2026-12-05 12:54:29+0800: ";
    const auto say = [&prefix](const std::string& line) {
        std::fprintf(stderr, "%s%s\n", prefix.c_str(), line.c_str());
    };
    say("Running with following config:");
    for (const std::string& line : scenario.config) {
        say(line);
    }
    if (!scenario.version.empty()) {
        say("KataGo v" + scenario.version);
    }
    std::fflush(stderr);
    if (scenario.ready) {
        say("Started, ready to begin handling requests");
        std::fflush(stderr);
    }
    Output output;
    MockEngine engine(scenario, log, output, log_path);
    std::atomic<bool> reading{true};
    std::thread scheduler([&] {
        while (reading.load()) {
            engine.Tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        engine.Tick();
    });
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty()) {
            engine.Accept(line);
        }
    }
    reading.store(false);
    scheduler.join();
    log.Write("exit", "stdin-closed");
    return 0;
}

int LateWriterMain(const std::chrono::milliseconds delay, const std::filesystem::path& line_file,
                   const std::filesystem::path& log_path) {
    std::ifstream file(line_file, std::ios::binary);
    std::string line;
    std::getline(file, line);
    const std::string id = json::parse(line, nullptr, false).value("id", std::string());
    Log log(log_path);
    log.Write("late-armed", "final", id);
    std::this_thread::sleep_for(delay);
    std::printf("%s\n", line.c_str());
    std::fflush(stdout);
    log.Write("late-sent", "final", id);
    return 0;
}

int OrphanHostMain(const std::filesystem::path& scenario_path, const std::filesystem::path& ready_path,
                   const std::filesystem::path& log_path) {
    KataGoClientOptions options;
    options.executable = g_self;
    options.arguments = {"--mock-engine", scenario_path.string(), log_path.string()};
    const auto client = KataGoClient::Create(std::move(options));
    if (!client.has_value()) {
        return 72;
    }
    const std::filesystem::path temporary = ready_path.string() + ".tmp";
    {
        std::ofstream file(temporary, std::ios::binary);
        file << json{{"engine_pid", (*client)->ProcessIds().at(0)}, {"host_pid", CurrentProcessId()}}.dump()
             << "\n";
    }
    std::filesystem::rename(temporary, ready_path);
    // The point of this host is that it never gets to run a destructor.
    for (;;) {
        std::this_thread::sleep_for(std::chrono::hours(24));
    }
}
// ---- the tests' scaffolding --------------------------------------------------------------------------------------

struct Outcome {
    bool ok = false;
    KataGoResult result;
    EngineError error;
};

Outcome Unwrap(Expected<KataGoResult, EngineError> outcome) {
    if (outcome.has_value()) {
        Outcome value;
        value.ok = true;
        value.result = outcome.value();
        return value;
    }
    Outcome failure;
    failure.error = outcome.error();
    return failure;
}

std::string Describe(const Outcome& outcome) {
    if (outcome.ok) {
        return "ok visits=" + std::to_string(outcome.result.root_visits)
               + (outcome.result.was_cancelled ? " cancelled" : "") + (outcome.result.no_results ? " noResults" : "");
    }
    std::string text = "error " + std::to_string(static_cast<int>(outcome.error.code)) + ": " + outcome.error.message;
    if (outcome.error.query_id.has_value()) {
        text += " (query " + *outcome.error.query_id + ")";
    }
    return text;
}

bool FailedWith(const Outcome& outcome, const EngineErrorCode code) {
    return !outcome.ok && outcome.error.code == code;
}

// Whether a refused result carries `code`.
template <typename T>
bool RefusedWith(const Expected<T, EngineError>& result, const EngineErrorCode code) {
    return !result.has_value() && result.error().code == code;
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

// Runs `body` as a child coroutine and gives up on it after `limit`: a body that is still suspended then is
// cancelled, which the client answers by abandoning the query, and this coroutine fails.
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

// RunCoro runs one coroutine on a fresh io_context, on the calling thread, and returns what it returns
// (the name is not Run: that is a member of gtest's Test, which a TEST_F body inherits).
template <typename T>
T RunCoro(net::awaitable<T> body, const std::chrono::milliseconds limit = kLimit) {
    net::io_context io;
    std::optional<T> result;
    std::exception_ptr failure;
    net::steady_timer hard_limit(io);
    hard_limit.expires_after(kHardLimit);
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
                            const std::chrono::milliseconds limit = kLimit) {
    net::io_context io;
    std::vector<Outcome> outcomes(count);
    std::vector<std::string> problems;
    std::size_t finished = 0;
    net::steady_timer hard_limit(io);
    hard_limit.expires_after(limit + std::chrono::seconds(15));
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
    EXPECT_EQ(finished, count);
    return outcomes;
}

// Runs coroutines on a thread of its own, so that a test can act while they wait on the client.
class Session {
public:
    Session() : guard_(net::make_work_guard(io_)), thread_([this] { io_.run(); }) {}
    ~Session() {
        guard_.reset();
        thread_.join();
        io_.restart();
        io_.run();  // whatever was posted meanwhile, on this thread
    }

    // Starts `body` now; its outcome comes through the returned future.
    std::future<Outcome> Start(net::awaitable<Outcome> body, const std::chrono::milliseconds limit = kLimit) {
        const auto promise = std::make_shared<std::promise<Outcome>>();
        std::future<Outcome> future = promise->get_future();
        net::co_spawn(io_, Within(std::move(body), limit),
                      [promise](std::exception_ptr error, Outcome outcome) {
                          if (error) {
                              promise->set_exception(std::move(error));
                          } else {
                              promise->set_value(std::move(outcome));
                          }
                      });
        return future;
    }

private:
    net::io_context io_;
    net::executor_work_guard<net::io_context::executor_type> guard_;
    std::thread thread_;
};

// The outcome of a request started through a Session; fails the test when it does not come in time.
Outcome Get(std::future<Outcome>& future, const std::chrono::milliseconds limit = kWait) {
    if (future.wait_for(limit) != std::future_status::ready) {
        ADD_FAILURE() << "the request did not finish within " << limit.count() << " ms";
        return Outcome{};
    }
    return future.get();
}

// One query through the client. With `stop_after`, request_stop() is called that long after the wait began.
net::awaitable<Outcome> Analyze(KataGoClient& client, KataGoQuery query, std::stop_source stop,
                                const std::optional<std::chrono::milliseconds> stop_after = std::nullopt) {
    const auto timer = std::make_shared<net::steady_timer>(co_await net::this_coro::executor);
    if (stop_after.has_value()) {
        timer->expires_after(*stop_after);
        // The handler owns what it touches: it may still be queued when this coroutine is gone.
        timer->async_wait([timer, stop](const boost::system::error_code& error) mutable {
            if (!error) {
                stop.request_stop();
            }
        });
    }
    const Outcome outcome = Unwrap(co_await client.async_analyze(query, stop.get_token()));
    timer->cancel();
    co_return outcome;
}

// A valid query with one move, so that every package of it has turnNumber 1.
KataGoQuery Query(const std::string& id, const std::uint32_t visits = 100, const float komi = -3.5f,
                  const Color defender = Color::kBlack) {
    KataGoQuery query;
    query.query_id = id;
    query.initial_framed_board.black_stones.set(Coord{0, 0});
    query.initial_framed_board.white_stones.set(Coord{1, 0});
    query.moves = {ColoredMove{Color::kWhite, MoveOrPass::from_coord(Coord{1, 1})}};
    query.initial_player = Color::kWhite;
    query.defender_color = defender;
    query.calibrated_komi = komi;
    query.max_visits = visits;
    return query;
}

json Rule(const std::string& match, const json& fields = json::object()) {
    json rule = fields;
    rule["match"] = match;
    return rule;
}

// The client's own 95th percentile of its samples, figured the same way from the requests' own values, so
// that the two can be compared digit for digit.
double SamePercentile95(std::vector<double> samples) {
    if (samples.empty()) {
        return 0.0;
    }
    const std::size_t index = samples.size() - 1U - samples.size() / 20U;
    std::nth_element(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(index), samples.end());
    return samples[index];
}

} // namespace

// Every case shares this fixture so that the suite has one name for the acceptance command's -R filter.
class KataGoClientMockTest : public ::testing::Test {
protected:
    struct Mock {
        std::filesystem::path scenario;
        std::filesystem::path log;
    };

    static constexpr std::size_t kNone = static_cast<std::size_t>(-1);

    void SetUp() override {
        // One directory per test: a passing test removes its own and nothing of anybody else's.
        directory_ = std::filesystem::temp_directory_path()
                     / ("tsumego_katago_client_test_" + std::to_string(CurrentProcessId()) + "_"
                        + std::to_string(++serial_));
        std::filesystem::create_directories(directory_);
    }

    void TearDown() override {
        if (HasFailure()) {
            std::fprintf(stderr, "the mock's files of the failed test are in %s\n", directory_.string().c_str());
            return;  // left behind for inspection
        }
        std::error_code error;
        std::filesystem::remove_all(directory_, error);  // a file still held by a process is left behind
    }

    // A scenario file and an empty log: the mocks append to it.
    Mock NewMock() {
        static std::atomic<int> serial{0};
        const std::string name = std::to_string(++serial);
        Mock mock{directory_ / ("scenario_" + name + ".json"), directory_ / ("log_" + name + ".jsonl")};
        std::ofstream empty(mock.log, std::ios::binary | std::ios::trunc);
        return mock;
    }

    // A scenario: the engine behaves as v1.18.2 would, except where a rule matches the request's id.
    static json Scenario(const std::vector<json>& rules, const json& extra = json::object()) {
        json scenario = extra;
        scenario["rules"] = rules;
        return scenario;
    }

    static void WriteScenario(const Mock& mock, const json& document) {
        std::ofstream file(mock.scenario, std::ios::binary);
        file << document.dump() << "\n";
    }

    // Options that start the mock; the timeouts are short enough to keep the tests quick.
    static KataGoClientOptions Options(const Mock& mock) {
        KataGoClientOptions options;
        options.executable = g_self;
        options.arguments = {"--mock-engine", mock.scenario.string(), mock.log.string()};
        options.queue_timeout = std::chrono::seconds(20);
        options.cancel_drain_timeout = std::chrono::seconds(5);
        options.startup_timeout = std::chrono::seconds(20);
        options.shutdown_grace = std::chrono::seconds(3);
        return options;
    }

    static std::unique_ptr<KataGoClient> Start(KataGoClientOptions options) {
        auto client = KataGoClient::Create(std::move(options));
        if (!client.has_value()) {
            ADD_FAILURE() << "the client did not start: " << client.error().message;
            return nullptr;
        }
        return std::move(*client);
    }

    using Events = std::vector<LogEvent>;

    static Events Log(const Mock& mock) { return ReadLog(mock.log); }

    // Polls the mock's log until `done` accepts it, or gives up after the limit.
    static bool WaitFor(const Mock& mock, const std::function<bool(const Events&)>& done,
                        const std::chrono::milliseconds limit = kWait) {
        const Clock::time_point deadline = Clock::now() + limit;
        for (;;) {
            if (done(ReadLog(mock.log))) {
                return true;
            }
            if (Clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    // Polls the client's statistics until `done` accepts them.
    static bool WaitForStats(const KataGoClient& client, const std::function<bool(const KataGoClientStats&)>& done,
                             const std::chrono::milliseconds limit = kWait) {
        const Clock::time_point deadline = Clock::now() + limit;
        for (;;) {
            if (done(client.Stats())) {
                return true;
            }
            if (Clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    // The statistics on one line, for failure messages.
    static std::string StatsText(const KataGoClientStats& stats) {
        std::string text;
        const auto add = [&text](const std::string_view name, const std::uint64_t value) {
            text += name;
            text += "=" + std::to_string(value) + " ";
        };
        add("completed", stats.requests_completed);
        add("cancelled", stats.requests_cancelled);
        add("failed", stats.requests_failed);
        add("refused", stats.requests_refused);
        add("queue_full", stats.backpressure_rejections);
        add("queue_timeouts", stats.queue_timeouts);
        add("abandoned", stats.requests_abandoned);
        add("errors_with_id", stats.engine_errors_with_id);
        add("errors_without_id", stats.unattributed_errors);
        add("rules_warnings", stats.rules_warnings);
        add("drained", stats.drained_packages_discarded);
        add("stale", stats.stale_lines_dropped);
        add("interim", stats.interim_reports);
        add("echoes", stats.control_echoes);
        add("cancel_timeouts", stats.cancel_timeouts);
        add("generations", stats.generations_started);
        add("faults", stats.generation_faults);
        add("warmups", stats.warmups_completed);
        add("in_flight_peak", stats.in_flight_peak);
        add("queue_peak", stats.queue_peak);
        add("in_flight", stats.in_flight);
        add("queued", stats.queued);
        add("processes", stats.process_count);
        add("dispatch_samples", stats.dispatch_delays_ms_count);
        add("confirm_samples", stats.stop_confirm_delays_ms_count);
        add("handover_samples", stats.stop_handover_delays_ms_count);
        add("stop_to_caller_samples", stats.stop_to_caller_delays_ms_count);
        add("stop_samples_excluded", stats.stop_samples_excluded);
        return text;
    }

    // The mock's log as text, for failure messages.
    static std::string LogText(const Mock& mock) {
        std::string text;
        for (const LogEvent& event : Log(mock)) {
            text += std::to_string(event.t) + " " + std::to_string(event.pid) + " " + event.event + " " + event.kind
                    + " " + event.id + "\n";
        }
        return text;
    }

    // The mock received the analysis request whose id ends with `suffix` (":" + the caller's query id).
    static bool Received(const LogEvent& event, const std::string_view suffix) {
        return event.event == "recv" && event.kind == "request" && event.id.ends_with(suffix);
    }

    // The mock wrote a line of `kind` about the query whose id ends with `suffix`.
    static bool Sent(const LogEvent& event, const std::string_view kind, const std::string_view suffix = {}) {
        return event.event == "send" && event.kind == kind && (suffix.empty() || event.id.ends_with(suffix));
    }

    static std::size_t Count(const Events& events, const std::function<bool(const LogEvent&)>& predicate) {
        return static_cast<std::size_t>(std::count_if(events.begin(), events.end(), predicate));
    }

    static std::size_t IndexOf(const Events& events, const std::function<bool(const LogEvent&)>& predicate) {
        for (std::size_t index = 0; index < events.size(); ++index) {
            if (predicate(events[index])) {
                return index;
            }
        }
        return kNone;
    }

    // The positions of every event `predicate` accepts, in order.
    static std::vector<std::size_t> AllOf(const Events& events, const std::function<bool(const LogEvent&)>& predicate) {
        std::vector<std::size_t> positions;
        for (std::size_t index = 0; index < events.size(); ++index) {
            if (predicate(events[index])) {
                positions.push_back(index);
            }
        }
        return positions;
    }

    static std::vector<std::uint64_t> EnginePids(const Events& events) {
        std::set<std::uint64_t> pids;
        for (const LogEvent& event : events) {
            if (event.event == "open") {
                pids.insert(event.pid);
            }
        }
        return {pids.begin(), pids.end()};
    }

    std::filesystem::path directory_;
    static std::atomic<int> serial_;  // numbers the tests of this process, so that their directories differ
};

std::atomic<int> KataGoClientMockTest::serial_{0};

// ---- the cases ---------------------------------------------------------------------------------------------------

TEST_F(KataGoClientMockTest, ResultsComeFromTheFinalPackageInBothDefenderViews) {
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({
        Rule("interim", json{{"interim_first", true}, {"final_delay_ms", 60}}),
        Rule("turn", json{{"wrong_turn_first", true}}),
    }));
    std::unique_ptr<KataGoClient> client = Start(Options(mock));
    ASSERT_NE(client, nullptr);

    const Outcome black = RunCoro(Analyze(*client, Query("black", 111, -3.5f, Color::kBlack), std::stop_source{}));
    ASSERT_TRUE(black.ok) << Describe(black);
    EXPECT_EQ(black.result.root_visits, 111u);
    EXPECT_DOUBLE_EQ(black.result.root_winrate_defender, 0.6);
    EXPECT_DOUBLE_EQ(black.result.root_score_lead_defender, -3.5);
    EXPECT_FALSE(black.result.was_cancelled);
    EXPECT_FALSE(black.result.no_results);
    ASSERT_TRUE(black.result.root_ownership_defender.has_value());
    EXPECT_FLOAT_EQ((*black.result.root_ownership_defender)[0], 0.25f);
    ASSERT_EQ(black.result.move_infos.size(), 1u);
    EXPECT_TRUE(black.result.move_infos[0].move.is_pass());
    EXPECT_EQ(black.result.move_infos[0].visits, 110u);
    EXPECT_DOUBLE_EQ(black.result.move_infos[0].winrate_defender, 0.6);

    // The engine reports from BLACK's point of view: for a White defender every number is mirrored.
    const Outcome white = RunCoro(Analyze(*client, Query("white", 222, 7.5f, Color::kWhite), std::stop_source{}));
    ASSERT_TRUE(white.ok) << Describe(white);
    EXPECT_EQ(white.result.root_visits, 222u);
    EXPECT_DOUBLE_EQ(white.result.root_winrate_defender, 0.4);
    EXPECT_DOUBLE_EQ(white.result.root_score_lead_defender, -7.5);
    ASSERT_TRUE(white.result.root_ownership_defender.has_value());
    EXPECT_FLOAT_EQ((*white.result.root_ownership_defender)[0], -0.25f);

    // An interim report never passes for the answer, nor does a final package of another turn.
    const Outcome interim = RunCoro(Analyze(*client, Query("interim", 44), std::stop_source{}));
    ASSERT_TRUE(interim.ok) << Describe(interim);
    EXPECT_EQ(interim.result.root_visits, 44u);
    const Outcome wrong_turn = RunCoro(Analyze(*client, Query("turn", 33), std::stop_source{}));
    ASSERT_TRUE(wrong_turn.ok) << Describe(wrong_turn);
    EXPECT_EQ(wrong_turn.result.root_visits, 33u);

    const KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.requests_completed, 4u);
    EXPECT_EQ(stats.requests_failed, 0u);
    EXPECT_EQ(stats.requests_cancelled, 0u);
    EXPECT_EQ(stats.interim_reports, 1u);
    EXPECT_GE(stats.stale_lines_dropped, 1u);
    EXPECT_EQ(stats.generations_started, 1u);
    EXPECT_EQ(stats.process_count, 1u);
    EXPECT_EQ(stats.in_flight, 0u);
    EXPECT_EQ(stats.queued, 0u);
    ASSERT_EQ(client->ProcessIds().size(), 1u);
    EXPECT_TRUE(ProcessAlive(client->ProcessIds().at(0)));
    EXPECT_EQ(EnginePids(Log(mock)), client->ProcessIds());
}

TEST_F(KataGoClientMockTest, CallerIdsMayRepeatAndStillGetTheirOwnPackages) {
    // Two problems that use the same query id are in flight together: each must get its own package.
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({}));
    std::unique_ptr<KataGoClient> client = Start(Options(mock));
    ASSERT_NE(client, nullptr);
    const std::vector<Outcome> outcomes =
        RunAll(2, [&](const std::size_t index) {
            return Analyze(*client, Query("same", index == 0 ? 100u : 200u), std::stop_source{});
        });
    ASSERT_TRUE(outcomes[0].ok) << Describe(outcomes[0]);
    ASSERT_TRUE(outcomes[1].ok) << Describe(outcomes[1]);
    EXPECT_EQ(outcomes[0].result.root_visits, 100u);
    EXPECT_EQ(outcomes[1].result.root_visits, 200u);
    const KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.requests_completed, 2u);
    EXPECT_EQ(stats.in_flight_peak, 2u);
    const Events events = Log(mock);
    std::vector<std::string> wire_ids;
    for (const LogEvent& event : events) {
        if (Received(event, ":same")) {
            wire_ids.push_back(event.id);
        }
    }
    ASSERT_EQ(wire_ids.size(), 2u);
    // The ids on the wire differ: each carries the client's own sequence number.
    EXPECT_NE(wire_ids[0], wire_ids[1]);
}

TEST_F(KataGoClientMockTest, ControlEchoBeforeTheFinalPackageDoesNotReleaseTheRequest) {
    // The engine echoes the terminate at once but keeps searching for a while: the request ends with the
    // final package of the query, not with the echo.
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({
        Rule("held", json{{"final_delay_ms", -1},
                          {"terminate_final_delay_ms", 250},
                          {"terminated_no_results", false}}),
    }));
    KataGoClientOptions options = Options(mock);
    options.max_in_flight = 1;
    Session session;  // declared before the client, so that the client is destroyed first
    std::unique_ptr<KataGoClient> client = Start(std::move(options));
    ASSERT_NE(client, nullptr);
    std::stop_source stop;
    std::future<Outcome> held = session.Start(Analyze(*client, Query("held", 77), stop));
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return IndexOf(events, [](const LogEvent& event) { return Received(event, ":held"); }) != kNone;
    })) << "the engine never saw the request";

    const Clock::time_point stop_at = Clock::now();
    stop.request_stop();
    // With a single slot, this request can only go out once the first one has been released.
    std::future<Outcome> after = session.Start(Analyze(*client, Query("after-held", 88), std::stop_source{}));
    const Outcome first = Get(held);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - stop_at);
    ASSERT_TRUE(first.ok) << Describe(first) << "\nstats: " << StatsText(client->Stats()) << "\nlog:\n"
                          << LogText(mock);
    EXPECT_TRUE(first.result.was_cancelled);
    EXPECT_FALSE(first.result.no_results);
    EXPECT_EQ(first.result.root_visits, 77u);
    EXPECT_GE(elapsed, std::chrono::milliseconds(200)) << "the request ended before the engine's final package";
    const Outcome second = Get(after);
    ASSERT_TRUE(second.ok) << Describe(second);
    EXPECT_EQ(second.result.root_visits, 88u);

    const Events events = Log(mock);
    const std::size_t echo = IndexOf(events, [](const LogEvent& event) { return Sent(event, "echo"); });
    const std::size_t final = IndexOf(events, [](const LogEvent& event) { return Sent(event, "final"); });
    const std::size_t second_sent = IndexOf(events, [](const LogEvent& event) { return Received(event, ":after-held"); });
    ASSERT_NE(echo, kNone);
    ASSERT_NE(final, kNone);
    ASSERT_NE(second_sent, kNone);
    EXPECT_LT(echo, final) << "the mock echoes the terminate before it ends the query";
    EXPECT_LT(final, second_sent) << "the next request went out before the final package freed the slot";

    const KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.requests_completed, 2u);
    EXPECT_EQ(stats.requests_cancelled, 1u);
    EXPECT_EQ(stats.requests_failed, 0u);
    EXPECT_GE(stats.control_echoes, 1u);
    EXPECT_EQ(stats.dispatch_delays_ms_count, 1u);
    EXPECT_EQ(stats.stop_confirm_delays_ms_count, 1u);
    EXPECT_GE(stats.stop_confirm_delays_ms_p95, 200.0);
    EXPECT_LT(stats.stop_confirm_delays_ms_p95, 5000.0);
    EXPECT_GE(stats.dispatch_delays_ms_p95, 0.0);
    EXPECT_LT(stats.dispatch_delays_ms_p95, 1000.0);
    // The two later moments of the same request: from the package arriving and from the terminate being
    // written up to this coroutine resuming, which is a single sample each, so the whole is at least its part.
    EXPECT_EQ(stats.stop_handover_delays_ms_count, 1u);
    EXPECT_EQ(stats.stop_to_caller_delays_ms_count, 1u);
    EXPECT_GE(stats.stop_handover_delays_ms_p95, 0.0);
    EXPECT_LT(stats.stop_handover_delays_ms_p95, 5000.0);
    EXPECT_GE(stats.stop_to_caller_delays_ms_p95, stats.stop_confirm_delays_ms_p95);
    EXPECT_LT(stats.stop_to_caller_delays_ms_p95, 10000.0);
    EXPECT_EQ(stats.stop_samples_excluded, 0u);
    EXPECT_EQ(stats.in_flight, 0u);
    // The request's own pair. The confirmation runs to the final package, not to the echo the engine sent
    // as soon as it had the terminate.
    ASSERT_TRUE(first.result.cancel_timing.has_value());
    EXPECT_GE(first.result.cancel_timing->stop_confirm_ms, 200.0);
    EXPECT_LT(first.result.cancel_timing->stop_confirm_ms, 5000.0);
    EXPECT_EQ(stats.stop_confirm_delays_ms_p95, first.result.cancel_timing->stop_confirm_ms);
    EXPECT_EQ(stats.dispatch_delays_ms_p95, first.result.cancel_timing->cancel_dispatch_ms);
    EXPECT_FALSE(second.result.cancel_timing.has_value()) << "nobody stopped this request";
}

TEST_F(KataGoClientMockTest, StopBeforeDispatchCompletesAsCancelledWithoutSending) {
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({Rule("held", json{{"final_delay_ms", -1}})}));
    KataGoClientOptions options = Options(mock);
    options.max_in_flight = 1;
    Session session;  // declared before the client, so that the client is destroyed first
    std::unique_ptr<KataGoClient> client = Start(std::move(options));
    ASSERT_NE(client, nullptr);
    std::stop_source never;
    std::future<Outcome> held = session.Start(Analyze(*client, Query("held"), never));
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return IndexOf(events, [](const LogEvent& event) { return Received(event, ":held"); }) != kNone;
    })) << "the engine never saw the request";

    std::stop_source stop;
    std::future<Outcome> queued = session.Start(Analyze(*client, Query("queued", 123), stop));
    ASSERT_TRUE(WaitForStats(*client, [](const KataGoClientStats& stats) { return stats.queued == 1; }))
        << "the request was not queued";
    const Clock::time_point stop_at = Clock::now();
    stop.request_stop();
    const Outcome outcome = Get(queued, std::chrono::seconds(5));
    ASSERT_TRUE(outcome.ok) << Describe(outcome);
    EXPECT_TRUE(outcome.result.was_cancelled);
    EXPECT_TRUE(outcome.result.no_results);
    EXPECT_TRUE(outcome.result.move_infos.empty());
    EXPECT_EQ(outcome.result.root_visits, 0u);
    EXPECT_LT(Clock::now() - stop_at, std::chrono::seconds(2));
    // Never sent, so no terminate was written and no package confirmed one: it has no latencies, and none
    // may be made up for it.
    EXPECT_FALSE(outcome.result.cancel_timing.has_value());
    EXPECT_FALSE(outcome.error.query_id.has_value());

    const Events events = Log(mock);
    EXPECT_EQ(Count(events, [](const LogEvent& event) { return Received(event, ":queued"); }), 0u)
        << "a request cancelled before it was dispatched reached the engine";
    KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.requests_cancelled, 1u);
    EXPECT_EQ(stats.requests_completed, 1u);
    EXPECT_EQ(stats.in_flight, 1u);
    EXPECT_EQ(stats.queued, 0u);

    never.request_stop();
    const Outcome first = Get(held);
    ASSERT_TRUE(first.ok) << Describe(first);
    EXPECT_TRUE(first.result.was_cancelled);
    EXPECT_TRUE(first.result.no_results);
    // The request that was at the engine was terminated and confirmed: it carries both latencies.
    ASSERT_TRUE(first.result.cancel_timing.has_value());
    stats = client->Stats();
    EXPECT_EQ(stats.requests_cancelled, 2u);
    EXPECT_EQ(stats.requests_failed, 0u);
    // Only the request that had reached the engine needed a terminate.
    EXPECT_EQ(stats.dispatch_delays_ms_count, 1u);
    EXPECT_EQ(stats.stop_confirm_delays_ms_count, 1u);
    EXPECT_EQ(stats.stop_handover_delays_ms_count, 1u);
    EXPECT_EQ(stats.stop_to_caller_delays_ms_count, 1u);
    EXPECT_EQ(stats.dispatch_delays_ms_max, first.result.cancel_timing->cancel_dispatch_ms);
    EXPECT_EQ(stats.stop_confirm_delays_ms_max, first.result.cancel_timing->stop_confirm_ms);
}

TEST_F(KataGoClientMockTest, EngineCrashFailsInFlightRequestsAndRestarts) {
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({Rule("boom", json{{"crash", true}, {"crash_code", 7}, {"flood", 3}})}));
    std::unique_ptr<KataGoClient> client = Start(Options(mock));
    ASSERT_NE(client, nullptr);

    const Outcome crashed = RunCoro(Analyze(*client, Query("boom", 50), std::stop_source{}));
    EXPECT_FALSE(crashed.ok);
    ASSERT_TRUE(FailedWith(crashed, EngineErrorCode::kProcessCrashed)) << Describe(crashed);
    EXPECT_NE(crashed.error.message.find("exited with code 7"), std::string::npos) << Describe(crashed);
    EXPECT_EQ(crashed.error.query_id, std::optional<std::string>("boom"));

    // The process is replaced; the next query is answered by its successor.
    ASSERT_TRUE(WaitForStats(*client, [](const KataGoClientStats& stats) {
        return stats.generations_started == 2 && stats.process_count == 1;
    })) << "the engine was not restarted";
    const Outcome after = RunCoro(Analyze(*client, Query("after-ok", 55), std::stop_source{}));
    ASSERT_TRUE(after.ok) << Describe(after);
    EXPECT_EQ(after.result.root_visits, 55u);

    const KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.generations_started, 2u);
    EXPECT_EQ(stats.generation_faults, 1u);
    EXPECT_EQ(stats.requests_failed, 1u);
    EXPECT_EQ(stats.requests_completed, 1u);
    EXPECT_GE(stats.stale_lines_dropped, 3u);  // the lines the mock wrote with unknown ids
    EXPECT_EQ(stats.cancel_timeouts, 0u);
    EXPECT_EQ(stats.in_flight, 0u);
    const Events events = Log(mock);
    EXPECT_EQ(Count(events, [](const LogEvent& event) { return event.event == "exit" && event.kind == "crash"; }), 1u);
    ASSERT_EQ(EnginePids(events).size(), 2u);
    const std::vector<std::uint64_t> pids = client->ProcessIds();
    ASSERT_EQ(pids.size(), 1u);
    EXPECT_EQ(pids, std::vector<std::uint64_t>{events.back().pid});  // the successor logged last
    EXPECT_TRUE(ProcessAlive(pids.at(0)));
}

TEST_F(KataGoClientMockTest, APackageOfACrashedGenerationArrivingLateIsIgnored) {
    // The engine crashes while a query is under way, and the query's final package arrives after the
    // restart. The next problem reuses the caller's query id, so the two differ only in the process
    // generation on the wire.
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({Rule("late-crash", json{{"crash", true},
                                                          {"wire_prefix", "a1-"},
                                                          {"crash_code", 9},
                                                          {"visits", 77},
                                                          {"late_after_crash_ms", 500}})}));
    std::unique_ptr<KataGoClient> client = Start(Options(mock));
    ASSERT_NE(client, nullptr);

    const Outcome crashed = RunCoro(Analyze(*client, Query("late-crash", 77), std::stop_source{}));
    ASSERT_TRUE(FailedWith(crashed, EngineErrorCode::kProcessCrashed)) << Describe(crashed);

    const Outcome next = RunCoro(Analyze(*client, Query("late-crash", 88), std::stop_source{}));
    ASSERT_TRUE(next.ok) << Describe(next);
    EXPECT_EQ(next.result.root_visits, 88u);

    // The stale package has been written by now, into the pipe of the generation that crashed.
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return IndexOf(events, [](const LogEvent& event) { return event.event == "late-sent"; }) != kNone;
    })) << "the helper never wrote the late package";
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    const Outcome last = RunCoro(Analyze(*client, Query("late-last", 99), std::stop_source{}));
    ASSERT_TRUE(last.ok) << Describe(last);
    EXPECT_EQ(last.result.root_visits, 99u);
    const KataGoClientStats stats = client->Stats();
    EXPECT_GE(stats.stale_lines_dropped, 1u);
    EXPECT_EQ(stats.requests_completed, 2u);
    EXPECT_EQ(stats.requests_failed, 1u);
    EXPECT_EQ(stats.generation_faults, 1u);
    EXPECT_EQ(stats.cancel_timeouts, 0u);
    EXPECT_EQ(stats.in_flight, 0u);
    EXPECT_EQ(stats.queued, 0u);
}

TEST_F(KataGoClientMockTest, RulesSubstitutionWarningVoidsTheQueryAndDrainsTheFinalPackage) {
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({
        Rule("rules", json{{"rules_warning", "tromp-taylor"}, {"wrong_turn_first", true},
                           {"final_delay_ms", 400}, {"visits", 5000}}),
    }));
    KataGoClientOptions options = Options(mock);
    options.max_in_flight = 1;
    Session session;  // declared before the client, so that the client is destroyed first
    std::unique_ptr<KataGoClient> client = Start(std::move(options));
    ASSERT_NE(client, nullptr);
    std::future<Outcome> warned = session.Start(Analyze(*client, Query("rules"), std::stop_source{}));
    const Outcome outcome = Get(warned, std::chrono::seconds(5));
    ASSERT_FALSE(outcome.ok) << Describe(outcome);
    ASSERT_TRUE(FailedWith(outcome, EngineErrorCode::kRulesOverridden)) << Describe(outcome);
    EXPECT_EQ(outcome.error.query_id, std::optional<std::string>("rules"));
    EXPECT_EQ(outcome.error.actual_rules, std::optional<std::string>("tromp-taylor"));

    // The voided query keeps its slot until its final package has been drained, so this one waits for it.
    std::future<Outcome> after = session.Start(Analyze(*client, Query("after-rules", 123), std::stop_source{}));
    const Outcome second = Get(after);
    ASSERT_TRUE(second.ok) << Describe(second);
    EXPECT_EQ(second.result.root_visits, 123u);

    const Events events = Log(mock);
    const std::size_t drained = IndexOf(events, [](const LogEvent& event) { return Sent(event, "final", ":rules"); });
    const std::size_t second_sent =
        IndexOf(events, [](const LogEvent& event) { return Received(event, ":after-rules"); });
    ASSERT_NE(drained, kNone);
    ASSERT_NE(second_sent, kNone);
    EXPECT_LT(drained, second_sent) << "the next request went out before the voided query was drained";
    const KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.rules_warnings, 1u);
    EXPECT_GE(stats.stale_lines_dropped, 1u);
    EXPECT_EQ(stats.drained_packages_discarded, 1u);
    EXPECT_EQ(stats.requests_failed, 1u);
    EXPECT_EQ(stats.requests_completed, 1u);
    EXPECT_EQ(stats.requests_cancelled, 0u);
    EXPECT_EQ(stats.generation_faults, 0u);
    EXPECT_EQ(stats.in_flight, 0u);
}

TEST_F(KataGoClientMockTest, AnEngineErrorWithIdEndsOnlyItsOwnRequest) {
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({
        Rule("bad", json{{"error", "komi must be a number from -400.0 to 400.0"}}),
        Rule("slow", json{{"final_delay_ms", 200}}),
    }));
    std::unique_ptr<KataGoClient> client = Start(Options(mock));
    ASSERT_NE(client, nullptr);
    const std::vector<Outcome> outcomes =
        RunAll(2, [&](const std::size_t index) {
            return Analyze(*client, Query(index == 0 ? "slow" : "bad", index == 0 ? 11u : 22u), std::stop_source{});
        });
    ASSERT_TRUE(outcomes[0].ok) << Describe(outcomes[0]);
    EXPECT_EQ(outcomes[0].result.root_visits, 11u);
    EXPECT_FALSE(FailedWith(outcomes[1], EngineErrorCode::kRulesOverridden));
    ASSERT_TRUE(FailedWith(outcomes[1], EngineErrorCode::kProtocolError)) << Describe(outcomes[1]);
    EXPECT_EQ(outcomes[1].error.query_id, std::optional<std::string>("bad"));
    EXPECT_NE(outcomes[1].error.message.find("komi"), std::string::npos) << Describe(outcomes[1]);
    const KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.engine_errors_with_id, 1u);
    EXPECT_EQ(stats.requests_failed, 1u);
    EXPECT_EQ(stats.requests_completed, 1u);
    EXPECT_EQ(stats.generation_faults, 0u);
    EXPECT_EQ(stats.generations_started, 1u);
}

TEST_F(KataGoClientMockTest, AnErrorWithoutIdSettlesOnlyThatProcessAndRestartsIt) {
    // Two engines, one analysis each. The third query waits for a place; the engine that takes it then
    // reports an error that names no request. That engine and its requests are lost, the other is not.
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({
        Rule("holdA", json{{"final_delay_ms", -1}}),
        Rule("slowB", json{{"final_delay_ms", 300}}),
        Rule("noerr", json{{"error_without_id", "internal failure"}}),
    }));
    KataGoClientOptions options = Options(mock);
    options.process_count = 2;
    options.analysis_slots_per_process = 1;
    options.max_in_flight = 2;
    Session session;  // declared before the client, so that the client is destroyed first
    std::unique_ptr<KataGoClient> client = Start(std::move(options));
    ASSERT_NE(client, nullptr);
    ASSERT_EQ(client->ProcessIds().size(), 2u);

    std::stop_source never;
    std::future<Outcome> first = session.Start(Analyze(*client, Query("holdA", 10), never));
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return IndexOf(events, [](const LogEvent& event) { return Received(event, ":holdA"); }) != kNone;
    })) << "the engine never saw the first query";
    std::future<Outcome> second = session.Start(Analyze(*client, Query("slowB", 11), never));
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return IndexOf(events, [](const LogEvent& event) { return Received(event, ":slowB"); }) != kNone;
    })) << "the engine never saw the second query";
    std::future<Outcome> third = session.Start(Analyze(*client, Query("noerr", 12), never));
    ASSERT_TRUE(WaitForStats(*client, [](const KataGoClientStats& stats) { return stats.queued == 1; }))
        << "the third query was not queued";

    const Outcome of_second = Get(second);
    ASSERT_TRUE(of_second.ok) << Describe(of_second);
    EXPECT_EQ(of_second.result.root_visits, 11u);
    const Outcome of_third = Get(third, std::chrono::seconds(5));
    ASSERT_TRUE(FailedWith(of_third, EngineErrorCode::kProtocolError)) << Describe(of_third);
    EXPECT_NE(of_third.error.message.find("internal failure"), std::string::npos) << Describe(of_third);
    EXPECT_EQ(of_third.error.query_id, std::optional<std::string>("noerr"));
    // The other engine knows nothing of it: its query is still running.
    EXPECT_EQ(first.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);
    EXPECT_EQ(client->Stats().requests_failed, 1u);

    ASSERT_TRUE(WaitForStats(*client, [](const KataGoClientStats& stats) {
        return stats.generations_started == 3 && stats.process_count == 2;
    })) << "the engine that failed was not restarted";
    never.request_stop();
    const Outcome of_first = Get(first);
    ASSERT_TRUE(of_first.ok) << Describe(of_first);
    EXPECT_TRUE(of_first.result.was_cancelled);
    EXPECT_TRUE(of_first.result.no_results);

    const KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.unattributed_errors, 1u);
    EXPECT_EQ(stats.generation_faults, 1u);
    EXPECT_EQ(stats.requests_completed, 2u);
    EXPECT_EQ(stats.requests_cancelled, 1u);
    EXPECT_EQ(stats.requests_failed, 1u);
    EXPECT_EQ(stats.generations_started, 3u);
    EXPECT_EQ(stats.in_flight, 0u);
    EXPECT_EQ(EnginePids(Log(mock)).size(), 3u);
    const Outcome recovered = RunCoro(Analyze(*client, Query("recovered", 13), std::stop_source{}));
    ASSERT_TRUE(recovered.ok) << Describe(recovered);
    EXPECT_EQ(recovered.result.root_visits, 13u);
}

TEST_F(KataGoClientMockTest, ThousandConcurrentCancelsCompleteExactlyOnce) {
    // A thousand queries at once, each stopped at its own moment: before the client sees it, while it waits
    // for a place, or while the engine searches. Every one ends exactly once, as cancelled.
    for (int round = 0; round < 2; ++round) {
        const Mock mock = NewMock();
        WriteScenario(mock, Scenario({}, json{{"default_final_delay_ms", -1}}));
        KataGoClientOptions options = Options(mock);
        options.process_count = 2;
        options.analysis_slots_per_process = 4;
        options.max_in_flight = 8;
        options.max_queue = 2000;
        options.queue_timeout = std::chrono::seconds(30);
        options.cancel_drain_timeout = std::chrono::seconds(10);
        std::unique_ptr<KataGoClient> client = Start(std::move(options));
        ASSERT_NE(client, nullptr);

        const std::vector<Outcome> outcomes = RunAll(1000, [&](const std::size_t index) {
            std::stop_source stop;
            std::optional<std::chrono::milliseconds> stop_after;
            if (index % 5 == 0) {
                stop.request_stop();  // stopped before the client sees the query
            } else {
                stop_after = std::chrono::milliseconds(index % 37);
            }
            return Analyze(*client, Query("q" + std::to_string(index), static_cast<std::uint32_t>(100 + index)), stop, stop_after);
        }, std::chrono::seconds(60));
        std::size_t cancelled = 0;
        std::size_t without_results = 0;
        std::vector<double> dispatch;  // the latencies the requests report themselves
        std::vector<double> confirm;
        for (const Outcome& outcome : outcomes) {
            EXPECT_TRUE(outcome.ok) << Describe(outcome);
            if (outcome.ok) {
                cancelled += outcome.result.was_cancelled ? 1 : 0;
                without_results += outcome.result.no_results ? 1 : 0;
                if (outcome.result.cancel_timing.has_value()) {
                    dispatch.push_back(outcome.result.cancel_timing->cancel_dispatch_ms);
                    confirm.push_back(outcome.result.cancel_timing->stop_confirm_ms);
                }
            }
        }
        EXPECT_EQ(cancelled, 1000u);
        EXPECT_EQ(without_results, 1000u);

        // What the engines saw: no query twice, every query that arrived terminated exactly once.
        std::set<std::string> received;
        std::set<std::string> terminated;
        const Events events = Log(mock);
        for (const LogEvent& event : events) {
            if (event.event == "recv" && event.kind == "request") {
                EXPECT_TRUE(received.insert(event.id).second) << "the engine received " << event.id << " twice";
            } else if (event.event == "recv" && event.kind == "terminate") {
                EXPECT_TRUE(terminated.insert(event.id).second)
                    << "the engine was told to terminate " << event.id << " twice";
            } else if (event.event == "send" && event.kind == "final") {
                ADD_FAILURE() << "a cancelled query was answered with a package of results: " << event.id;
            }
        }
        EXPECT_EQ(terminated, received);
        EXPECT_GE(received.size(), 4u) << "no query reached the engines; the case checked nothing";
        EXPECT_EQ(Count(events, [](const LogEvent& event) { return Sent(event, "noResults"); }), received.size())
            << "not every terminated query was answered with exactly one noResults package";

        const KataGoClientStats stats = client->Stats();
        EXPECT_EQ(stats.requests_completed, 1000u);
        EXPECT_EQ(stats.requests_cancelled, 1000u);
        EXPECT_EQ(stats.requests_failed, 0u);
        EXPECT_EQ(stats.requests_abandoned, 0u);
        EXPECT_EQ(stats.generation_faults, 0u);
        EXPECT_EQ(stats.cancel_timeouts, 0u);
        EXPECT_EQ(stats.stop_samples_excluded, 0u);
        EXPECT_EQ(stats.in_flight, 0u);
        EXPECT_EQ(stats.queued, 0u);
        // Each terminate that went out has its dispatch sample, its confirmation, and the handover to the
        // caller that followed it.
        EXPECT_EQ(stats.dispatch_delays_ms_count, received.size());
        EXPECT_EQ(stats.stop_confirm_delays_ms_count, received.size());
        EXPECT_EQ(stats.stop_handover_delays_ms_count, received.size());
        EXPECT_EQ(stats.stop_to_caller_delays_ms_count, received.size());
        EXPECT_EQ(stats.control_echoes, received.size());
        // Every request the engines terminated reports its own pair, and the statistics are made of exactly
        // those pairs: the same count, and the same extremes and 95th percentiles, digit for digit. The
        // requests stopped before they were sent report none, and no number stands in for them.
        EXPECT_EQ(dispatch.size(), received.size());
        EXPECT_EQ(confirm.size(), received.size());
        ASSERT_FALSE(dispatch.empty());
        EXPECT_EQ(stats.dispatch_delays_ms_max, *std::max_element(dispatch.begin(), dispatch.end()));
        EXPECT_EQ(stats.stop_confirm_delays_ms_max, *std::max_element(confirm.begin(), confirm.end()));
        EXPECT_EQ(stats.dispatch_delays_ms_p95, SamePercentile95(dispatch));
        EXPECT_EQ(stats.stop_confirm_delays_ms_p95, SamePercentile95(confirm));
    }
}

TEST_F(KataGoClientMockTest, QueueBackpressureRejectsBeyondTheBoundAndTimesOutTheRest) {
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({Rule("held", json{{"final_delay_ms", -1}})}));
    KataGoClientOptions options = Options(mock);
    options.max_in_flight = 1;
    options.max_queue = 2;
    options.queue_timeout = std::chrono::milliseconds(400);
    Session session;  // declared before the client, so that the client is destroyed first
    std::unique_ptr<KataGoClient> client = Start(std::move(options));
    ASSERT_NE(client, nullptr);
    std::stop_source never;
    std::future<Outcome> held = session.Start(Analyze(*client, Query("held"), never));
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return IndexOf(events, [](const LogEvent& event) { return Received(event, ":held"); }) != kNone;
    })) << "the engine never saw the request";

    const Clock::time_point started = Clock::now();
    const std::vector<Outcome> outcomes =
        RunAll(4, [&](const std::size_t index) {
            return Analyze(*client, Query("q" + std::to_string(index), static_cast<std::uint32_t>(10 + index)), std::stop_source{});
        }, std::chrono::seconds(20));
    EXPECT_LT(Clock::now() - started, std::chrono::seconds(5)) << "a refused query was kept waiting";

    // The first two took the two places in the queue and timed out there; the others were refused at once.
    for (std::size_t index = 0; index < outcomes.size(); ++index) {
        ASSERT_TRUE(FailedWith(outcomes[index], EngineErrorCode::kQueueBackpressureTimeout))
            << "query " << index << ": " << Describe(outcomes[index]);
        EXPECT_EQ(outcomes[index].error.query_id, std::optional<std::string>("q" + std::to_string(index)));
    }
    EXPECT_NE(outcomes[0].error.message.find("waited"), std::string::npos) << Describe(outcomes[0]);
    EXPECT_NE(outcomes[1].error.message.find("waited"), std::string::npos) << Describe(outcomes[1]);
    EXPECT_NE(outcomes[2].error.message.find("full"), std::string::npos) << Describe(outcomes[2]);
    EXPECT_NE(outcomes[3].error.message.find("full"), std::string::npos) << Describe(outcomes[3]);

    const Events events = Log(mock);
    EXPECT_EQ(Count(events, [](const LogEvent& event) { return event.event == "recv" && event.kind == "request"; }),
              1u) << "a query that was refused or timed out reached the engine";
    KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.backpressure_rejections, 2u);
    EXPECT_EQ(stats.queue_timeouts, 2u);
    EXPECT_EQ(stats.queue_peak, 2u);
    EXPECT_EQ(stats.in_flight_peak, 1u);
    EXPECT_EQ(stats.requests_failed, 4u);
    EXPECT_EQ(stats.queued, 0u);
    EXPECT_EQ(stats.in_flight, 1u);

    never.request_stop();
    const Outcome outcome = Get(held);
    ASSERT_TRUE(outcome.ok) << Describe(outcome);
    EXPECT_TRUE(outcome.result.was_cancelled);
    stats = client->Stats();
    EXPECT_EQ(stats.requests_completed, 1u);
    EXPECT_EQ(stats.in_flight, 0u);
}

TEST_F(KataGoClientMockTest, ACancelThatTheEngineIgnoresTimesOutAndRestartsTheEngine) {
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({Rule("ignore", json{{"final_delay_ms", -1}, {"ignore_terminate", true}}),
                                  Rule("after-restart", json{{"final_delay_ms", -1},
                                                             {"terminate_final_delay_ms", 120}})}));
    KataGoClientOptions options = Options(mock);
    options.cancel_drain_timeout = std::chrono::milliseconds(300);
    Session session;  // declared before the client, so that the client is destroyed first
    std::unique_ptr<KataGoClient> client = Start(std::move(options));
    ASSERT_NE(client, nullptr);
    ASSERT_EQ(client->ProcessIds().size(), 1u);
    const std::uint64_t wedged_pid = client->ProcessIds().at(0);

    std::stop_source stop;
    std::future<Outcome> ignored = session.Start(Analyze(*client, Query("ignore", 30), stop));
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return IndexOf(events, [](const LogEvent& event) { return Received(event, ":ignore"); }) != kNone;
    })) << "the engine never saw the request";
    const Clock::time_point stop_at = Clock::now();
    stop.request_stop();
    const Outcome outcome = Get(ignored, std::chrono::seconds(5));
    ASSERT_TRUE(FailedWith(outcome, EngineErrorCode::kCancelTimeout)) << Describe(outcome);
    EXPECT_NE(outcome.error.message.find("terminate"), std::string::npos) << Describe(outcome);
    EXPECT_EQ(outcome.error.query_id, std::optional<std::string>("ignore"));
    EXPECT_GE(Clock::now() - stop_at, std::chrono::milliseconds(250));

    KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.cancel_timeouts, 1u);
    EXPECT_EQ(stats.generation_faults, 1u);
    EXPECT_EQ(stats.requests_failed, 1u);
    // The terminate was written, but never confirmed: its sample is left out of the stop statistics.
    EXPECT_EQ(stats.dispatch_delays_ms_count, 1u);
    EXPECT_EQ(stats.stop_confirm_delays_ms_count, 0u);
    EXPECT_EQ(stats.stop_handover_delays_ms_count, 0u);
    EXPECT_EQ(stats.stop_to_caller_delays_ms_count, 0u);
    EXPECT_EQ(stats.stop_samples_excluded, 1u);
    EXPECT_EQ(stats.control_echoes, 1u);  // the echo was noted, and changes nothing

    // The wedged engine is replaced, and the old one is gone.
    ASSERT_TRUE(WaitForStats(*client, [](const KataGoClientStats& current) {
        return current.generations_started == 2 && current.process_count == 1;
    })) << "the engine was not restarted";
    EXPECT_NE(client->ProcessIds().at(0), wedged_pid);
    EXPECT_TRUE(WaitForExit(wedged_pid, std::chrono::seconds(10))) << "the wedged engine outlived its fault";
    const Outcome recovered = RunCoro(Analyze(*client, Query("recovered", 42), std::stop_source{}));
    ASSERT_TRUE(recovered.ok) << Describe(recovered);
    EXPECT_EQ(recovered.result.root_visits, 42u);
    EXPECT_FALSE(recovered.result.cancel_timing.has_value()) << "nobody stopped this request";

    // The request the wedged engine never confirmed returned an error, so it has no result to carry latencies
    // in. A request stopped on the replacement engine reports its own pair, the only confirmation the
    // statistics hold.
    std::stop_source later_stop;
    std::future<Outcome> later = session.Start(Analyze(*client, Query("after-restart", 43), later_stop));
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return IndexOf(events, [](const LogEvent& event) { return Received(event, ":after-restart"); }) != kNone;
    })) << "the engine never saw the request";
    later_stop.request_stop();
    const Outcome confirmed = Get(later);
    ASSERT_TRUE(confirmed.ok) << Describe(confirmed);
    ASSERT_TRUE(confirmed.result.cancel_timing.has_value());
    stats = client->Stats();
    EXPECT_EQ(stats.dispatch_delays_ms_count, 2u);
    EXPECT_EQ(stats.stop_confirm_delays_ms_count, 1u);
    EXPECT_EQ(stats.stop_confirm_delays_ms_p95, confirmed.result.cancel_timing->stop_confirm_ms);
    EXPECT_EQ(stats.stop_confirm_delays_ms_max, confirmed.result.cancel_timing->stop_confirm_ms);
    EXPECT_EQ(stats.stop_samples_excluded, 1u);
}

TEST_F(KataGoClientMockTest, AStoppedRequestCarriesTheLatenciesTheStatisticsSampled) {
    // The two latencies of a stopped request ride on its own result, and they are the very numbers the
    // statistics counted: one reading of the clock at each of the three moments, differenced the same way.
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({Rule("held", json{{"final_delay_ms", -1},
                                                   {"terminate_final_delay_ms", 250}})}));
    Session session;  // declared before the client, so that the client is destroyed first
    std::unique_ptr<KataGoClient> client = Start(Options(mock));
    ASSERT_NE(client, nullptr);
    std::stop_source stop;
    std::future<Outcome> held = session.Start(Analyze(*client, Query("held", 77), stop));
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return IndexOf(events, [](const LogEvent& event) { return Received(event, ":held"); }) != kNone;
    })) << "the engine never saw the request";

    stop.request_stop();
    const Outcome outcome = Get(held);
    ASSERT_TRUE(outcome.ok) << Describe(outcome);
    ASSERT_TRUE(outcome.result.was_cancelled);
    ASSERT_TRUE(outcome.result.cancel_timing.has_value());
    const KataGoCancelTiming timing = *outcome.result.cancel_timing;
    EXPECT_GE(timing.cancel_dispatch_ms, 0.0);
    EXPECT_LT(timing.cancel_dispatch_ms, 1000.0);
    EXPECT_GE(timing.stop_confirm_ms, 200.0) << "the confirmation ended before the engine's final package";
    EXPECT_LT(timing.stop_confirm_ms, 5000.0);

    // One sample of each: what the statistics report is this request's own pair, digit for digit.
    const KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.dispatch_delays_ms_count, 1u);
    EXPECT_EQ(stats.stop_confirm_delays_ms_count, 1u);
    EXPECT_EQ(stats.dispatch_delays_ms_p95, timing.cancel_dispatch_ms);
    EXPECT_EQ(stats.stop_confirm_delays_ms_p95, timing.stop_confirm_ms);
    EXPECT_EQ(stats.dispatch_delays_ms_max, timing.cancel_dispatch_ms);
    EXPECT_EQ(stats.stop_confirm_delays_ms_max, timing.stop_confirm_ms);
    EXPECT_EQ(stats.stop_samples_excluded, 0u);
}

TEST_F(KataGoClientMockTest, EachOfTwoStoppedRequestsKeepsItsOwnLatencies) {
    // Two requests are stopped together; the engine confirms one after 60 ms and the other after 600 ms.
    // Each result names its own confirmation: the pair is carried by the request, not looked up by its id.
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({Rule("quick", json{{"final_delay_ms", -1}, {"terminate_final_delay_ms", 60}}),
                                  Rule("slow", json{{"final_delay_ms", -1}, {"terminate_final_delay_ms", 600}})}));
    Session session;  // declared before the client, so that the client is destroyed first
    std::unique_ptr<KataGoClient> client = Start(Options(mock));
    ASSERT_NE(client, nullptr);
    std::stop_source both;
    std::future<Outcome> quick = session.Start(Analyze(*client, Query("quick", 100), both));
    std::future<Outcome> slow = session.Start(Analyze(*client, Query("slow", 200), both));
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return Count(events, [](const LogEvent& event) {
            return Received(event, ":quick") || Received(event, ":slow");
        }) == 2;
    })) << "the engine never saw both requests";

    both.request_stop();
    const Outcome first = Get(quick);
    const Outcome second = Get(slow);
    ASSERT_TRUE(first.ok) << Describe(first);
    ASSERT_TRUE(second.ok) << Describe(second);
    ASSERT_TRUE(first.result.cancel_timing.has_value());
    ASSERT_TRUE(second.result.cancel_timing.has_value());
    EXPECT_LT(first.result.cancel_timing->stop_confirm_ms, 400.0)
        << "the quickly confirmed request was given another request's confirmation";
    EXPECT_GE(second.result.cancel_timing->stop_confirm_ms, 500.0)
        << "the slowly confirmed request was given another request's confirmation";
    const KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.stop_confirm_delays_ms_count, 2u);
    EXPECT_EQ(stats.stop_confirm_delays_ms_max,
              std::max(first.result.cancel_timing->stop_confirm_ms, second.result.cancel_timing->stop_confirm_ms));
}

TEST_F(KataGoClientMockTest, TwoRequestsWithOneIdEachKeepTheirOwnCancelTiming) {
    // The caller's id is "twice" for both requests. One is at the engine; the other waits in the queue behind
    // it and is stopped first. It never reaches the engine, so it has no latencies, and none may be made up
    // for it or taken from the other request.
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({Rule("twice", json{{"final_delay_ms", -1},
                                                    {"terminate_final_delay_ms", 250}})}));
    KataGoClientOptions options = Options(mock);
    options.max_in_flight = 1;
    Session session;  // declared before the client, so that the client is destroyed first
    std::unique_ptr<KataGoClient> client = Start(std::move(options));
    ASSERT_NE(client, nullptr);
    std::stop_source first_stop;
    std::stop_source second_stop;
    std::future<Outcome> at_engine = session.Start(Analyze(*client, Query("twice", 100), first_stop));
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return IndexOf(events, [](const LogEvent& event) { return Received(event, ":twice"); }) != kNone;
    })) << "the engine never saw the request";
    std::future<Outcome> queued = session.Start(Analyze(*client, Query("twice", 200), second_stop));
    ASSERT_TRUE(WaitForStats(*client, [](const KataGoClientStats& stats) { return stats.queued == 1; }))
        << "the request was not queued";

    second_stop.request_stop();
    const Outcome second = Get(queued);
    ASSERT_TRUE(second.ok) << Describe(second);
    EXPECT_TRUE(second.result.was_cancelled);
    EXPECT_FALSE(second.result.cancel_timing.has_value()) << "a request stopped before it was sent has no latencies";

    first_stop.request_stop();
    const Outcome first = Get(at_engine);
    ASSERT_TRUE(first.ok) << Describe(first);
    ASSERT_TRUE(first.result.cancel_timing.has_value()) << "the request that was at the engine lost its latencies";
    EXPECT_GE(first.result.cancel_timing->stop_confirm_ms, 200.0);
    const KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.dispatch_delays_ms_count, 1u);
    EXPECT_EQ(stats.stop_confirm_delays_ms_count, 1u);
}

TEST_F(KataGoClientMockTest, ARequestThatEndedByItselfCarriesNoCancelTiming) {
    // Nothing stopped this request, so it has no cancel to time. A stop that comes once its result is in
    // hand dispatches nothing and is confirmed by nothing.
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({Rule("plain", json{{"final_delay_ms", 20}})}));
    std::stop_source late;
    std::unique_ptr<KataGoClient> client = Start(Options(mock));
    ASSERT_NE(client, nullptr);
    const Outcome outcome = RunCoro(Analyze(*client, Query("plain", 55), late));
    ASSERT_TRUE(outcome.ok) << Describe(outcome);
    EXPECT_FALSE(outcome.result.was_cancelled);
    EXPECT_FALSE(outcome.result.cancel_timing.has_value());

    late.request_stop();
    EXPECT_FALSE(WaitForStats(*client, [](const KataGoClientStats& stats) {
        return stats.dispatch_delays_ms_count != 0 || stats.stop_confirm_delays_ms_count != 0;
    }, std::chrono::milliseconds(200))) << "a stop after the result was timed as a cancellation";
    EXPECT_EQ(client->Stats().requests_cancelled, 0u);
}

TEST_F(KataGoClientMockTest, ACancelTimingNeedsAllThreeMoments) {
    // The rule behind KataGoResult::cancel_timing, decided from the three moments alone. It guards a race
    // that cannot be staged here: the final package of a stopped request may arrive before its terminate is
    // written. The request then ends with only the stop on record, and no latencies may be made up for it.
    using engine_detail::CancelTimingOf;
    using engine_detail::Milliseconds;
    using engine_detail::StopMoments;
    const Clock::time_point origin{};
    const Clock::time_point stop = origin + std::chrono::milliseconds(10);
    const Clock::time_point written = origin + std::chrono::milliseconds(13);
    const Clock::time_point arrived = origin + std::chrono::milliseconds(33);

    std::size_t with_sample = 0;
    for (std::uint32_t mask = 0; mask < 8; ++mask) {
        StopMoments moments;
        moments.stop = (mask & 1U) != 0U ? std::optional<Clock::time_point>(stop) : std::nullopt;
        moments.terminate_written = (mask & 2U) != 0U ? std::optional<Clock::time_point>(written) : std::nullopt;
        moments.final_arrived = (mask & 4U) != 0U ? std::optional<Clock::time_point>(arrived) : std::nullopt;
        const std::optional<KataGoCancelTiming> timing = CancelTimingOf(moments);
        EXPECT_EQ(timing.has_value(), mask == 7U) << "moments on record: mask " << mask;
        with_sample += timing.has_value() ? 1 : 0;
    }
    EXPECT_EQ(with_sample, 1u);

    // With all three on record the pair is the differences of the adjacent moments, nothing else.
    const std::optional<KataGoCancelTiming> timing = CancelTimingOf(StopMoments{stop, written, arrived});
    ASSERT_TRUE(timing.has_value());
    EXPECT_EQ(timing->cancel_dispatch_ms, Milliseconds(written - stop));
    EXPECT_EQ(timing->stop_confirm_ms, Milliseconds(arrived - written));
    EXPECT_DOUBLE_EQ(timing->cancel_dispatch_ms, 3.0);
    EXPECT_DOUBLE_EQ(timing->stop_confirm_ms, 20.0);

    // The two ways a stopped request ends without a sample: stopped before it was sent, and ended by its own
    // final package before the terminate was written.
    EXPECT_FALSE(CancelTimingOf(StopMoments{stop, std::nullopt, std::nullopt}).has_value());
    EXPECT_FALSE(CancelTimingOf(StopMoments{stop, std::nullopt, arrived}).has_value());
}

TEST_F(KataGoClientMockTest, StartupRefusesAnEngineThatIsNotThePinnedOne) {
    const auto refused = [](const KataGoClientOptions& options) {
        auto client = KataGoClient::Create(options);
        EXPECT_FALSE(client.has_value()) << "the client started although the engine must be refused";
        return client.has_value() ? EngineError{} : client.error();
    };

    {  // another version
        const Mock mock = NewMock();
        WriteScenario(mock, Scenario({}, json{{"version", "1.17.0"}}));
        const EngineError error = refused(Options(mock));
        EXPECT_EQ(error.code, EngineErrorCode::kProtocolError) << error.message;
        EXPECT_NE(error.message.find("1.17.0"), std::string::npos) << error.message;
        EXPECT_NE(error.message.find("1.18.2"), std::string::npos) << error.message;
        const Events events = Log(mock);
        ASSERT_FALSE(events.empty());
        EXPECT_TRUE(WaitForExit(events.front().pid, std::chrono::seconds(10)))
            << "the refused engine was left running";
    }
    {  // a start-up banner without the full-history lock
        const Mock mock = NewMock();
        WriteScenario(mock, Scenario({}, json{{"config", json::array({
            "reportAnalysisWinratesAs = BLACK",
            "ignorePreRootHistory = true",
            "ignoreAllHistory = false",
        })}}));
        const EngineError error = refused(Options(mock));
        EXPECT_EQ(error.code, EngineErrorCode::kProtocolError) << error.message;
        EXPECT_NE(error.message.find("ignorePreRootHistory = false"), std::string::npos) << error.message;
    }
    {  // a crash before the ready line
        const Mock mock = NewMock();
        WriteScenario(mock, Scenario({}, json{{"crash_on_start", true}}));
        const EngineError error = refused(Options(mock));
        EXPECT_EQ(error.code, EngineErrorCode::kProcessCrashed) << error.message;
        EXPECT_NE(error.message.find("code 3"), std::string::npos) << error.message;
    }
    {  // no ready line at all
        const Mock mock = NewMock();
        WriteScenario(mock, Scenario({}, json{{"ready", false}}));
        KataGoClientOptions options = Options(mock);
        options.startup_timeout = std::chrono::milliseconds(800);
        const Clock::time_point started = Clock::now();
        const EngineError error = refused(std::move(options));
        EXPECT_EQ(error.code, EngineErrorCode::kProcessCrashed) << error.message;
        EXPECT_NE(error.message.find("not ready"), std::string::npos) << error.message;
        EXPECT_LT(Clock::now() - started, std::chrono::seconds(10));
    }
    {  // with the version check turned off, the version is the caller's business
        const Mock mock = NewMock();
        WriteScenario(mock, Scenario({}, json{{"version", "0.99.0"}}));
        KataGoClientOptions options = Options(mock);
        options.expected_version.clear();
        std::unique_ptr<KataGoClient> client = Start(std::move(options));
        ASSERT_NE(client, nullptr);
        const Outcome outcome = RunCoro(Analyze(*client, Query("any", 15), std::stop_source{}));
        ASSERT_TRUE(outcome.ok) << Describe(outcome);
    }
}

TEST_F(KataGoClientMockTest, AWarmupQueryRunsOnEveryFreshEngineBeforeTraffic) {
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({Rule("boom", json{{"crash", true}, {"crash_code", 5}})}));
    KataGoClientOptions options = Options(mock);
    options.warmup_query = Query("warm", 55);
    std::unique_ptr<KataGoClient> client = Start(std::move(options));
    ASSERT_NE(client, nullptr);

    const Outcome real = RunCoro(Analyze(*client, Query("real", 66), std::stop_source{}));
    ASSERT_TRUE(real.ok) << Describe(real);
    EXPECT_EQ(real.result.root_visits, 66u);
    Events events = Log(mock);
    const std::size_t warm_sent = IndexOf(events, [](const LogEvent& event) { return Received(event, ":warm-up"); });
    const std::size_t warm_done = IndexOf(events, [](const LogEvent& event) { return Sent(event, "final", ":warm-up"); });
    const std::size_t real_sent = IndexOf(events, [](const LogEvent& event) { return Received(event, ":real"); });
    ASSERT_NE(warm_sent, kNone);
    ASSERT_NE(warm_done, kNone);
    ASSERT_NE(real_sent, kNone);
    EXPECT_LT(warm_sent, warm_done);
    EXPECT_LT(warm_done, real_sent) << "a query went out before the warm-up had finished";
    KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.warmups_completed, 1u);
    EXPECT_EQ(stats.requests_completed, 1u) << "the warm-up counts as no request";
    EXPECT_EQ(stats.in_flight_peak, 1u);

    // The engine that replaces a crashed one is warmed up as well.
    const Outcome crashed = RunCoro(Analyze(*client, Query("boom"), std::stop_source{}));
    ASSERT_TRUE(FailedWith(crashed, EngineErrorCode::kProcessCrashed)) << Describe(crashed);
    ASSERT_TRUE(WaitForStats(*client, [](const KataGoClientStats& current) {
        return current.generations_started == 2 && current.process_count == 1;
    })) << "the engine was not restarted";
    const Outcome again = RunCoro(Analyze(*client, Query("real2", 77), std::stop_source{}));
    ASSERT_TRUE(again.ok) << Describe(again);
    events = Log(mock);
    const std::vector<std::size_t> warm_sends = AllOf(events, [](const LogEvent& event) { return Received(event, ":warm-up"); });
    ASSERT_EQ(warm_sends.size(), 2u);
    const std::size_t again_sent = IndexOf(events, [](const LogEvent& event) { return Received(event, ":real2"); });
    ASSERT_NE(again_sent, kNone);
    EXPECT_GT(again_sent, warm_sends[1]) << "a query went out before the second warm-up";
    stats = client->Stats();
    EXPECT_EQ(stats.warmups_completed, 2u);
    EXPECT_EQ(stats.requests_completed, 2u);
    EXPECT_EQ(stats.requests_failed, 1u);
}

TEST_F(KataGoClientMockTest, IdleClearCacheIsSentOnlyWhileNothingIsInFlight) {
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({Rule("slow", json{{"final_delay_ms", 250}})}));
    KataGoClientOptions options = Options(mock);
    options.idle_clear_cache_interval = std::chrono::milliseconds(400);
    std::unique_ptr<KataGoClient> client = Start(std::move(options));
    ASSERT_NE(client, nullptr);

    const Outcome slow = RunCoro(Analyze(*client, Query("slow", 20), std::stop_source{}));
    ASSERT_TRUE(slow.ok) << Describe(slow);
    EXPECT_EQ(Count(Log(mock), [](const LogEvent& event) {
        return event.event == "recv" && event.kind == "clear_cache";
    }), 0u) << "clear_cache went out while a query was running";

    // Once nothing is in flight, the engines are told to clear their cache at the interval.
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return Count(events, [](const LogEvent& event) {
            return event.event == "recv" && event.kind == "clear_cache";
        }) >= 3;
    }, std::chrono::seconds(5))) << "clear_cache is not sent while the engines are idle";
    const Events events = Log(mock);
    const std::size_t query_done = IndexOf(events, [](const LogEvent& event) { return Sent(event, "final", ":slow"); });
    std::vector<LogEvent> clears;
    for (const LogEvent& event : events) {
        if (event.event == "recv" && event.kind == "clear_cache") {
            clears.push_back(event);
        }
    }
    ASSERT_GE(clears.size(), 3u);
    EXPECT_NE(query_done, kNone);
    EXPECT_GT(clears.front().t, events[query_done].t);
    for (std::size_t index = 1; index < clears.size(); ++index) {
        EXPECT_GE(clears[index].t - clears[index - 1].t, 300) << "clear_cache came faster than the interval";
    }
    const Outcome quick = RunCoro(Analyze(*client, Query("quick", 33), std::stop_source{}));
    ASSERT_TRUE(quick.ok) << Describe(quick);
    EXPECT_EQ(quick.result.root_visits, 33u);
    EXPECT_GE(client->Stats().control_echoes, 3u);
}

TEST_F(KataGoClientMockTest, AQueryTheEngineWouldRejectIsRefusedBeforeItIsSent) {
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({}));
    std::unique_ptr<KataGoClient> client = Start(Options(mock));
    ASSERT_NE(client, nullptr);

    KataGoQuery other_rules = Query("bad-rules", 30);
    other_rules.rules = "tromp-taylor";
    const Outcome refused = RunCoro(Analyze(*client, other_rules, std::stop_source{}));
    ASSERT_TRUE(FailedWith(refused, EngineErrorCode::kProtocolError)) << Describe(refused);
    EXPECT_NE(refused.error.message.find("rules"), std::string::npos) << Describe(refused);
    EXPECT_EQ(refused.error.query_id, std::optional<std::string>("bad-rules"));
    EXPECT_EQ(Count(Log(mock), [](const LogEvent& event) { return event.event == "recv"; }), 0u)
        << "an invalid query reached the engine";

    const Outcome good = RunCoro(Analyze(*client, Query("good", 31), std::stop_source{}));
    ASSERT_TRUE(good.ok) << Describe(good);
    const KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.requests_refused, 1u);
    EXPECT_EQ(stats.requests_failed, 1u);
    EXPECT_EQ(stats.requests_completed, 1u);
    EXPECT_EQ(stats.in_flight, 0u);
}

TEST_F(KataGoClientMockTest, ACallerThatStopsWaitingMakesTheClientTerminateTheQuery) {
    // The coroutine that asked is cancelled while it waits. Nobody will read an outcome, but the engine
    // must still be told to stop, and the place must come back.
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({Rule("held", json{{"final_delay_ms", -1}})}));
    KataGoClientOptions options = Options(mock);
    options.max_in_flight = 1;
    std::unique_ptr<KataGoClient> client = Start(std::move(options));
    ASSERT_NE(client, nullptr);

    bool timed_out = false;
    try {
        RunCoro(Analyze(*client, Query("held", 40), std::stop_source{}), std::chrono::milliseconds(300));
    } catch (const std::runtime_error& error) {
        timed_out = std::string(error.what()).find("time limit") != std::string::npos;
    }
    EXPECT_TRUE(timed_out) << "the query was answered although the engine holds it";

    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return IndexOf(events, [](const LogEvent& event) { return event.event == "recv" && event.kind == "terminate"; }) != kNone;
    })) << "the engine was never told to terminate the abandoned query";
    ASSERT_TRUE(WaitForStats(*client, [](const KataGoClientStats& stats) { return stats.requests_abandoned == 1; }));
    const Outcome recovered = RunCoro(Analyze(*client, Query("recovered", 41), std::stop_source{}));
    ASSERT_TRUE(recovered.ok) << Describe(recovered);
    EXPECT_EQ(recovered.result.root_visits, 41u);
    const KataGoClientStats stats = client->Stats();
    EXPECT_EQ(stats.requests_abandoned, 1u);
    EXPECT_EQ(stats.requests_completed, 2u) << "the abandoned query ends with the engine's own final package";
    EXPECT_EQ(stats.requests_cancelled, 1u);
    EXPECT_EQ(stats.requests_failed, 0u);
    EXPECT_EQ(stats.generation_faults, 0u);
    EXPECT_EQ(stats.in_flight, 0u);
}

TEST_F(KataGoClientMockTest, ClosingTheClientFailsPendingRequestsAndStopsTheEngines) {
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({Rule("hold", json{{"final_delay_ms", -1}})}));
    KataGoClientOptions options = Options(mock);
    options.max_in_flight = 2;
    Session session;  // declared before the client, so that the client is destroyed first
    std::unique_ptr<KataGoClient> client = Start(std::move(options));
    ASSERT_NE(client, nullptr);

    std::stop_source never;
    std::vector<std::future<Outcome>> pending;
    for (std::size_t index = 0; index < 3; ++index) {
        pending.push_back(
            session.Start(Analyze(*client, Query("hold" + std::to_string(index), static_cast<std::uint32_t>(10 + index)), never)));
    }
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return Count(events, [](const LogEvent& event) { return event.event == "recv" && event.kind == "request"; })
               == 2;
    })) << "two queries should be running on the engine";
    ASSERT_EQ(client->Stats().queued, 1u);
    const std::vector<std::uint64_t> pids = client->ProcessIds();
    ASSERT_EQ(pids.size(), 1u);

    // The destructor ends every query at once with the same reason, and does not wait for the grace period
    // when the engine leaves on its own after the end of its stdin.
    const Clock::time_point closed_at = Clock::now();
    client.reset();
    EXPECT_LT(Clock::now() - closed_at, std::chrono::seconds(2)) << "closing took as long as the shutdown grace";

    for (std::size_t index = 0; index < pending.size(); ++index) {
        const Outcome outcome = Get(pending[index], std::chrono::seconds(5));
        ASSERT_TRUE(FailedWith(outcome, EngineErrorCode::kProtocolError)) << Describe(outcome);
        EXPECT_NE(outcome.error.message.find("closed"), std::string::npos) << Describe(outcome);
        EXPECT_EQ(outcome.error.query_id, std::optional<std::string>("hold" + std::to_string(index)));
    }
    for (const std::uint64_t pid : pids) {
        EXPECT_TRUE(WaitForExit(pid, std::chrono::seconds(10))) << "an engine outlived the client that started it";
    }
    const Events events = Log(mock);
    EXPECT_EQ(Count(events, [](const LogEvent& event) {
        return event.event == "exit" && event.kind == "stdin-closed";
    }), 1u) << "the engine should leave by itself when its stdin ends";
}

TEST_F(KataGoClientMockTest, TwoClientsStartTheirEnginesAtTheSameTime) {
    // Every client has an engine thread of its own, but starting an engine touches process-wide state too: on
    // Windows each engine gets three pipes named by one counter for the whole process, and on POSIX each one
    // is forked, where Boost.Process's fork notice takes a lock that belongs to the whole process (it is off
    // by the PUBLIC compile definition of tsumego_engine_client, which this target inherits; the mock engine
    // below starts a helper process through the same launcher). Two clients starting at one signal must both
    // come up whole, with engines of their own, and both must work after it. Should a launch ever hang again,
    // no case can end it from inside, since the client waits for its engine thread: the suite's watchdog in
    // main and the CTest timeout are what bound this one.
    constexpr std::uint32_t kEngines = 3;
    for (int round = 0; round < 5; ++round) {
        const Mock mocks[2] = {NewMock(), NewMock()};
        for (const Mock& mock : mocks) {
            WriteScenario(mock, Scenario({}));
        }
        const auto options = [&mocks](const std::size_t which) {
            KataGoClientOptions value = Options(mocks[which]);
            value.process_count = kEngines;
            value.max_in_flight = 2 * kEngines;
            return value;
        };
        std::unique_ptr<KataGoClient> clients[2];
        std::string refusals[2];
        std::latch together(3);
        const auto start = [&](const std::size_t which) {
            together.arrive_and_wait();
            auto client = KataGoClient::Create(options(which));
            if (!client.has_value()) {
                refusals[which] = client.error().message;
                return;
            }
            clients[which] = std::move(*client);
        };
        // The two threads call Create() at one signal, so that their launches interleave. The start is
        // bounded: a client that does not come up says so within its start-up timeout.
        const Clock::time_point begun = Clock::now();
        {
            std::jthread first(start, std::size_t{0});
            std::jthread second(start, std::size_t{1});
            together.arrive_and_wait();
        }
        EXPECT_LT(Clock::now() - begun, kLimit) << "the two clients did not come up within the limit of one";

        SCOPED_TRACE("round " + std::to_string(round));
        for (const std::size_t which : {std::size_t{0}, std::size_t{1}}) {
            ASSERT_NE(clients[which], nullptr) << "client " << which << " did not start: " << refusals[which];
            const KataGoClientStats stats = clients[which]->Stats();
            EXPECT_EQ(stats.generations_started, kEngines) << StatsText(stats);
            EXPECT_EQ(stats.process_count, kEngines) << StatsText(stats);
            EXPECT_EQ(stats.generation_faults, 0u) << StatsText(stats);
            EXPECT_EQ(EnginePids(Log(mocks[which])).size(), kEngines) << LogText(mocks[which]);
        }

        // Both serve at once, and each answer is the one its own client was asked for.
        Outcome answers[2];
        const auto ask = [&](const std::size_t which) {
            answers[which] = RunCoro(Analyze(*clients[which],
                                             Query("q" + std::to_string(which), static_cast<std::uint32_t>(40 + which)),
                                             std::stop_source{}));
        };
        {
            std::jthread first(ask, std::size_t{0});
            std::jthread second(ask, std::size_t{1});
        }
        for (const std::size_t which : {std::size_t{0}, std::size_t{1}}) {
            ASSERT_TRUE(answers[which].ok) << Describe(answers[which]);
            EXPECT_EQ(answers[which].result.root_visits, 40u + which);
            const KataGoClientStats stats = clients[which]->Stats();
            EXPECT_EQ(stats.requests_completed, 1u) << StatsText(stats);
            EXPECT_EQ(stats.requests_failed, 0u) << StatsText(stats);
        }
    }
}

TEST_F(KataGoClientMockTest, OptionsComeFromTheVerifiedManifest) {
    EngineManifest manifest;
    manifest.engine_version = "1.18.2";
    manifest.backend = EngineBackend::kTensorRT;
    manifest.executable_path = "C:/engine/katago.exe";
    manifest.model_path = "C:/engine/model.bin.gz";
    manifest.analysis_config_path = "C:/engine/analysis.cfg";
    EngineAnalysisConfig& config = manifest.analysis_config;
    config.report_analysis_winrates_as = "BLACK";
    config.max_analysis_threads = 2;
    config.engine_process_count = 2;
    config.max_in_flight = 4;
    config.max_queue = 64;

    const auto options = KataGoClientOptionsFromManifest(manifest);
    ASSERT_TRUE(options.has_value()) << options.error().message;
    EXPECT_EQ(options->executable, std::filesystem::path("C:/engine/katago.exe"));
    EXPECT_EQ(options->arguments, (std::vector<std::string>{
        "analysis", "-config", "C:/engine/analysis.cfg", "-model", "C:/engine/model.bin.gz"}));
    EXPECT_EQ(options->working_directory, std::filesystem::path("C:/engine"));
    EXPECT_EQ(options->expected_version, std::string("1.18.2"));
    EXPECT_EQ(options->required_config_lines, (std::vector<std::string>{
        "reportAnalysisWinratesAs = BLACK", "ignorePreRootHistory = false", "ignoreAllHistory = false"}));
    EXPECT_EQ(options->process_count, 2u);
    EXPECT_EQ(options->max_in_flight, 4u);
    EXPECT_EQ(options->max_queue, 64u);
    EXPECT_EQ(options->analysis_slots_per_process, 2u);
    // The TensorRT backend gets its warm-up query on every fresh engine; the others do not need one.
    ASSERT_TRUE(options->warmup_query.has_value());
    EXPECT_EQ(options->warmup_query->max_visits, 8u);
    manifest.backend = EngineBackend::kCudaCudnn;
    const auto cuda = KataGoClientOptionsFromManifest(manifest);
    ASSERT_TRUE(cuda.has_value()) << cuda.error().message;
    EXPECT_FALSE(cuda->warmup_query.has_value());

    // A manifest that lets the engine forget history, or without the pool sizes, starts nothing.
    config.ignore_pre_root_history = true;
    EXPECT_TRUE(RefusedWith(KataGoClientOptionsFromManifest(manifest), EngineErrorCode::kProtocolError));
    config.ignore_pre_root_history = false;
    config.max_analysis_threads = 0;
    EXPECT_TRUE(RefusedWith(KataGoClientOptionsFromManifest(manifest), EngineErrorCode::kProtocolError));
}

TEST_F(KataGoClientMockTest, ATamperedManifestRefusesToStartTheClient) {
#ifdef _WIN32
    constexpr const char* kPlatform = "windows";
#elif defined(__APPLE__)
    constexpr const char* kPlatform = "macos";
#else
    constexpr const char* kPlatform = "linux";
#endif
    const std::filesystem::path source =
        std::filesystem::path(TSUMEGO_SOURCE_DIR) / "bench" / "manifests" / ("engine_manifest." + std::string(kPlatform) + ".json");
    if (!std::filesystem::exists(source)) {
        GTEST_SKIP() << "no frozen manifest for this platform: " << source;
    }
    json document;
    {
        std::ifstream file(source, std::ios::binary);
        file >> document;
    }
    // One note changed: the document no longer matches the self hash it still carries.
    document["notes"] = document.value("notes", std::string()) + " (edited)";
    const std::filesystem::path copy = directory_ / "engine_manifest.tampered.json";
    {
        std::ofstream file(copy, std::ios::binary);
        file << document.dump(1, ' ') << "\n";
    }
    const auto client = OpenKataGoClient(copy);  // the default verification: kCore
    ASSERT_FALSE(client.has_value()) << "the client started from a manifest that was edited";
    EXPECT_EQ(client.error().code, EngineErrorCode::kProtocolError) << client.error().message;
    EXPECT_NE(client.error().message.find("self hash"), std::string::npos) << client.error().message;

    // An intact manifest in identity-only mode is readable, but launching also requires the engine files.
    ManifestLoadOptions identity_only;
    identity_only.verification = ManifestVerification::kIdentity;
    identity_only.engine_root = directory_;
    ASSERT_TRUE(LoadEngineManifest(source, identity_only).has_value());
    const auto missing_engine = OpenKataGoClient(source, identity_only);
    ASSERT_FALSE(missing_engine.has_value());
    EXPECT_EQ(missing_engine.error().code, EngineErrorCode::kProtocolError);
    EXPECT_NE(missing_engine.error().message.find("engine.executable: file not found"), std::string::npos)
        << missing_engine.error().message;
}

TEST_F(KataGoClientMockTest, OptionsThatCannotWorkAreRefusedWithoutStartingAnything) {
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({}));
    const std::vector<std::function<void(KataGoClientOptions&)>> changes = {
        [](KataGoClientOptions& options) { options.executable.clear(); },
        [](KataGoClientOptions& options) { options.process_count = 0; },
        [](KataGoClientOptions& options) { options.max_in_flight = 0; },
        [](KataGoClientOptions& options) { options.analysis_slots_per_process = 0; },
        [](KataGoClientOptions& options) { options.queue_timeout = std::chrono::milliseconds(0); },
        [](KataGoClientOptions& options) { options.cancel_drain_timeout = std::chrono::milliseconds(0); },
        [](KataGoClientOptions& options) { options.startup_timeout = std::chrono::milliseconds(-1); },
        [](KataGoClientOptions& options) { options.shutdown_grace = std::chrono::milliseconds(0); },
    };
    for (const auto& change : changes) {
        KataGoClientOptions options = Options(mock);
        change(options);
        const auto client = KataGoClient::Create(std::move(options));
        EXPECT_TRUE(RefusedWith(client, EngineErrorCode::kProtocolError))
            << (client.has_value() ? std::string("the client started") : client.error().message);
    }
    // No engine was ever started: the mock writes to its log as the first thing it does.
    EXPECT_TRUE(ReadLog(mock.log).empty());
}

#if defined(_WIN32) || defined(__linux__)
TEST_F(KataGoClientMockTest, KillingTheHostLeavesNoEngineProcessBehind) {
    // The host that owns the client is ended from outside. None of its destructors run: Windows uses the
    // job object, and Linux uses PR_SET_PDEATHSIG bound to the PID captured before fork.
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({}));
    const std::filesystem::path ready = directory_ / "orphan_ready.json";
    net::io_context io;
    process::process host(
        io, process::filesystem::path(g_self.native()),
        std::vector<std::string>{"--orphan-host", mock.scenario.string(), ready.string(), mock.log.string()},
        process::process_stdio{nullptr, nullptr, nullptr});
    const Clock::time_point deadline = Clock::now() + std::chrono::seconds(60);
    while (!std::filesystem::exists(ready) && Clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ASSERT_TRUE(std::filesystem::exists(ready)) << "the host never started its engine";
    json info;
    {
        std::ifstream file(ready, std::ios::binary);
        file >> info;
    }
    const std::uint64_t engine_pid = info.at("engine_pid").get<std::uint64_t>();
    const std::uint64_t host_pid = info.at("host_pid").get<std::uint64_t>();
    ASSERT_TRUE(ProcessAlive(engine_pid));
    ASSERT_TRUE(ProcessAlive(host_pid));
    EXPECT_NE(engine_pid, CurrentProcessId());

    boost::system::error_code error;
    host.terminate(error);
    ASSERT_FALSE(error) << error.message();
    host.wait();
    EXPECT_TRUE(WaitForExit(engine_pid, std::chrono::seconds(10)))
        << "the engine outlived the host that started it: a katago.exe would be left behind";
}
#endif // _WIN32 / __linux__

TEST_F(KataGoClientMockTest, QueueMsSamplesRealWaitForQueuedAndZeroForImmediateDispatch) {
    const Mock mock = NewMock();
    WriteScenario(mock, Scenario({
        Rule("first", json{{"final_delay_ms", 160}}),
        Rule("second", json{{"final_delay_ms", 10}}),
        Rule("queued-cancel", json{{"final_delay_ms", 10}}),
    }));
    KataGoClientOptions options = Options(mock);
    options.max_in_flight = 1u;
    options.max_queue = 4u;
    options.queue_timeout = std::chrono::seconds(2);
    Session session;
    std::unique_ptr<KataGoClient> client = Start(std::move(options));
    ASSERT_NE(client, nullptr);

    std::stop_source stop1;
    std::stop_source stop2;
    std::stop_source stop3;
    std::future<Outcome> f1 = session.Start(Analyze(*client, Query("first", 20), stop1));
    ASSERT_TRUE(WaitFor(mock, [](const Events& events) {
        return IndexOf(events, [](const LogEvent& e) { return Received(e, ":first"); }) != kNone;
    }));
    std::future<Outcome> f2 = session.Start(Analyze(*client, Query("second", 20), stop2));
    // Give f2 a moment to sit in queue while f1 holds the single slot, then enqueue f3 and cancel it queued.
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    std::future<Outcome> f3 = session.Start(Analyze(*client, Query("queued-cancel", 20), stop3));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    stop3.request_stop();

    const Outcome o3 = Get(f3, std::chrono::seconds(5));
    const Outcome o1 = Get(f1, std::chrono::seconds(5));
    const Outcome o2 = Get(f2, std::chrono::seconds(5));

    ASSERT_TRUE(o1.ok) << Describe(o1);
    ASSERT_TRUE(o2.ok) << Describe(o2);
    ASSERT_TRUE(o3.ok) << Describe(o3);
    EXPECT_TRUE(o3.result.was_cancelled);

    ASSERT_TRUE(o1.result.queue_ms.has_value());
    EXPECT_EQ(*o1.result.queue_ms, 0u);
    ASSERT_TRUE(o2.result.queue_ms.has_value());
    EXPECT_GE(*o2.result.queue_ms, 80u);
    ASSERT_TRUE(o3.result.queue_ms.has_value());
    EXPECT_GE(*o3.result.queue_ms, 15u);
}

int main(int argc, char** argv) {
    // A process that must not hang must not sit on a runtime dialog either: whatever ends the process says
    // why first. Unbuffered output, so that nothing is lost when it does.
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
    g_self = std::filesystem::absolute(std::filesystem::path(argv[0]));
    const std::vector<std::string> arguments(argv + 1, argv + argc);
    if (arguments.size() == 3 && arguments[0] == "--mock-engine") {
        return MockMain(arguments[1], arguments[2]);
    }
    if (arguments.size() == 4 && arguments[0] == "--mock-late-writer") {
        return LateWriterMain(std::chrono::milliseconds(std::stoi(arguments[1])), arguments[2], arguments[3]);
    }
    if (arguments.size() == 4 && arguments[0] == "--orphan-host") {
        return OrphanHostMain(arguments[1], arguments[2], arguments[3]);
    }
    ::testing::InitGoogleTest(&argc, argv);
    std::atomic<bool> suite_done{false};
    std::thread watchdog([&suite_done] {
        const Clock::time_point deadline = Clock::now() + kSuiteLimit;
        while (!suite_done.load() && Clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        if (!suite_done.load()) {
            std::fprintf(stderr,
                         "\n*** the suite did not end within %lld s: an engine launch or an engine is stuck;"
                         " ending the process ***\n",
                         static_cast<long long>(kSuiteLimit.count()));
            std::fflush(stderr);
            std::_Exit(98);
        }
    });
    const int result = RUN_ALL_TESTS();
    suite_done.store(true);
    watchdog.join();
    return result;
}
