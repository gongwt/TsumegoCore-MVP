// T5.1: tsumego-eval as a child process, over pipes.
//
// EvalCliTest starts the real command line with bytes on its stdin and reads the bytes it writes: the exit
// code, the summary lines, the traces and the messages. Every trace is then read back by
// bench/scripts/verify_eval_output.py: the schema, and verify_trajectory_record with its own problem.
//
// Two engines can stand behind the manifest the command line is given.
//   * The real one, from the platform manifest (engine_manifest.<os>.json in the source tree, or the one
//     TSUMEGO_LIVE_MANIFEST names), started when it is installed where the manifest looks: $TSUMEGO_ENGINE_ROOT,
//     or wherever the manifest loader picks by default. Without a manifest for the platform, or without an
//     installed engine, those cases are skipped and say so.
//   * A stand-in, tsumego-eval-stand-in: the same manifest with the engine, the model and the config
//     replaced by files the test makes, so that an engine that dies at its start or on a query can be had
//     without a real one, and cheaply. What the stand-in does is named in its config's first line, and it
//     puts a marker file beside its config when it starts: the proof that an engine was started at all,
//     where the command line need not start one.
//
// The cases that need no engine are run with a manifest naming the stand-in and look at its marker.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio.hpp>
#include <boost/process/v2/default_launcher.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/process/v2/start_dir.hpp>
#include <boost/process/v2/stdio.hpp>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#endif

#include "engine/canonical_json.hpp"
#include "engine/manifest_loader.hpp"
#include "framing/tsumego_framer.hpp"
#include "picosha2.h"
#include "service/solver_service.hpp"
#include "topology/benson.hpp"

namespace {

namespace process = boost::process::v2;
namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace tsumego::v1;
using Clock = std::chrono::steady_clock;

// How long one run may take. A real engine is hashed before it is started (about a second in Release, the
// better part of a minute in Debug), and a batch against it spends its budgets.
constexpr Clock::duration kStandInRun{std::chrono::seconds(240)};
constexpr Clock::duration kLiveRun{std::chrono::seconds(900)};
constexpr Clock::duration kOneAnswer{std::chrono::seconds(60)};

// The design document's example: what tsumego-eval prints for tests/fixtures/corner_two_eyes.jsonl.
constexpr std::string_view kDesignSummary =
    R"JSON({"problem_id":"corner-two-eyes","best_status":"kUnconditionalAlive","evidence_level":"kRuleProven","best_moves":[],"goal_proving_move":null,"status_goal_achieved":false,"tiebreak_optimization_completed":false,"all_candidates_evaluated":false,"root_optimality_confirmed":false,"history_assumption":"kFreshSetup","stop_reason":"kRuleTerminated"})JSON";

// The board of the fixture, with one stone of the wall left out: the base board of a game history that
// ends on the fixture's board.
constexpr std::string_view kTwoEyesSgf = "(;FF[4]GM[1]SZ[19]PL[B]AB[aa][ba][ca][da][ea][ab][cb][eb][ac][bc][cc][dc][ec])";
constexpr std::string_view kTwoEyesBaseSgf = "(;FF[4]GM[1]SZ[19]PL[B]AB[aa][ba][ca][da][ea][ab][cb][eb][ac][bc][cc][dc])";
// An enclosed corner group with one liberty: nothing settles it at the root, so it reaches the engine.
constexpr std::string_view kEnclosedSgf = "(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])";
// The same board as the end of a game history: Black's bb and White's cc are its last two moves, and the
// base board is the board without them.
constexpr std::string_view kEnclosedBaseSgf = "(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab]AW[ca][cb][ac][bc])";
constexpr std::string_view kEnclosedHistory = R"JSON([["B","bb"],["W","cc"]])JSON";

std::string Text(const std::string_view text) {
    return std::string(text);
}

std::string Quoted(const std::string_view text) {
    return R"JSON(")JSON" + std::string(text) + R"JSON(")JSON";
}

// The fixture's board, settled by rule, under another name.
std::string TwoEyes(const std::string_view name) {
    return "{" + Quoted("problem_id") + ":" + Quoted(name) + "," + Quoted("sgf") + ":" + Quoted(kTwoEyesSgf) + "," +
           Quoted("target_coord") + ":" + Quoted("cb") + "," + Quoted("polarity") + ":" + Quoted("kLive") + "," +
           Quoted("history_origin") + ":" + Quoted("kSetupPosition") + "}";
}

// The enclosed group, Black to play for its life: the engine is asked.
std::string ReachingTheEngine(const std::string_view name) {
    return "{" + Quoted("problem_id") + ":" + Quoted(name) + "," + Quoted("sgf") + ":" + Quoted(kEnclosedSgf) + "," +
           Quoted("target_coord") + ":" + Quoted("ba") + "," + Quoted("polarity") + ":" + Quoted("kLive") + "," +
           Quoted("survival_semantics") + ":" + Quoted("kKeepOriginalChain") + "," +
           Quoted("history_origin") + ":" + Quoted("kSetupPosition") + "}";
}

// The same record with a budget of its own, as JSON without the braces' outside: {"total_query_budget":1}.
std::string WithBudget(std::string record, const std::string& budget) {
    record.pop_back();
    return record + ",\"budget\":" + budget + "}";
}

// The same board, White to play and to kill: one move ends it by rule. The score tiebreak is switched off
// (`optimize_sente_and_score`, on by default), the form this kill was first measured in.
std::string ToKill(const std::string_view name) {
    std::string record = ReachingTheEngine(name);
    const std::string white = "(;FF[4]GM[1]SZ[19]PL[W]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])";
    record.replace(record.find(Text(kEnclosedSgf)), Text(kEnclosedSgf).size(), white);
    record.replace(record.find(Quoted("kLive")), Quoted("kLive").size(), Quoted("kKill"));
    record.pop_back();
    return record + R"(,"optimize_sente_and_score":false})";
}

// A game history for the fixture's board. `moves` replaces the two moves that end on it.
std::string History(const std::string_view name, const std::string_view moves, const std::string_view board = kTwoEyesSgf,
                    const std::string_view base = kTwoEyesBaseSgf) {
    return "{" + Quoted("problem_id") + ":" + Quoted(name) + "," + Quoted("sgf") + ":" + Quoted(board) + "," +
           Quoted("target_coord") + ":" + Quoted("cb") + "," + Quoted("polarity") + ":" + Quoted("kLive") + "," +
           Quoted("history_origin") + ":" + Quoted("kGameHistory") + "," +
           Quoted("history_base_board") + ":" + Quoted(base) + "," + Quoted("pre_moves") + ":" + Text(moves) + "}";
}

// ---- text and files ------------------------------------------------------------------------------------------

std::string Utf8(const fs::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

fs::path FromUtf8(const std::string& text) {
    return fs::path(std::u8string_view(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

std::string EnvironmentVariable(const char* const name) {
#ifdef _WIN32
    char* value = nullptr;
    std::size_t size = 0U;
    if (_dupenv_s(&value, &size, name) != 0 || value == nullptr) {
        return {};
    }
    std::string text(value);
    free(value);
    return text;
#else
    const char* const value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
#endif
}

void SetEnvironmentVariable(const char* const name, const std::string& value) {
#ifdef _WIN32
    (void)_putenv_s(name, value.c_str());
#else
    if (value.empty()) {
        unsetenv(name);
    } else {
        setenv(name, value.c_str(), 1);
    }
#endif
}

// Sets an environment variable and puts the old value back when it goes out of scope.
class EnvironmentRestore {
public:
    EnvironmentRestore(const char* const name, const std::string& value)
        : name_(name), before_(EnvironmentVariable(name)) {
        SetEnvironmentVariable(name_, value);
    }

    ~EnvironmentRestore() { SetEnvironmentVariable(name_, before_); }

    EnvironmentRestore(const EnvironmentRestore&) = delete;
    EnvironmentRestore& operator=(const EnvironmentRestore&) = delete;

private:
    const char* const name_;
    const std::string before_;
};

std::optional<std::string> ReadFile(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return std::nullopt;
    }
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

void WriteFile(const fs::path& path, const std::string_view bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    file.close();
    if (!file) {
        throw std::runtime_error("cannot write " + Utf8(path));
    }
}

// The lines of a text, each without its LF. A last line without one is a line too.
std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t at = 0U;
    while (at < text.size()) {
        const std::size_t end = text.find('\n', at);
        if (end == std::string::npos) {
            lines.push_back(text.substr(at));
            break;
        }
        lines.push_back(text.substr(at, end - at));
        at = end + 1U;
    }
    return lines;
}

std::string Sha256(const std::string_view bytes) {
    return picosha2::hash256_hex_string(bytes.begin(), bytes.end());
}

std::uint64_t CurrentProcessId() {
#ifdef _WIN32
    return static_cast<std::uint64_t>(::GetCurrentProcessId());
#else
    return static_cast<std::uint64_t>(getpid());
#endif
}

[[maybe_unused]] std::string SystemErrorText() {
    return std::generic_category().message(errno);
}

// ---- a child process over pipes -----------------------------------------------------------------------------

// What a command line gets on Windows (wide, so that every path arrives as it is spelled) and elsewhere.
#ifdef _WIN32
using Argument = std::wstring;
#else
using Argument = std::string;
#endif

std::vector<Argument> Arguments(const std::vector<std::string>& words) {
    std::vector<Argument> arguments;
    for (const std::string& word : words) {
        arguments.push_back(FromUtf8(word).native());
    }
    return arguments;
}

#ifdef _WIN32
using NativeHandle = HANDLE;
constexpr NativeHandle kNoHandle = nullptr;

// No console window flashes when the command line is started from a windowless host.
struct NoConsoleWindow {
    boost::system::error_code on_setup(process::windows::default_launcher& launcher, const process::filesystem::path&,
                                       std::wstring&) const {
        launcher.creation_flags |= CREATE_NO_WINDOW;
        return {};
    }
};
#else
using NativeHandle = int;
constexpr NativeHandle kNoHandle = -1;
#endif

long ReadSome(const NativeHandle handle, char* const data, const std::size_t capacity) {
#ifdef _WIN32
    DWORD got = 0;
    if (!::ReadFile(handle, data, static_cast<DWORD>(capacity), &got, nullptr)) {
        return -1;
    }
    return static_cast<long>(got);
#else
    return static_cast<long>(::read(handle, data, capacity));
#endif
}

bool WriteSome(const NativeHandle handle, const char* const data, const std::size_t size) {
#ifdef _WIN32
    DWORD put = 0;
    return ::WriteFile(handle, data, static_cast<DWORD>(size), &put, nullptr) && put == size;
#else
    return ::write(handle, data, size) == static_cast<long>(size);
#endif
}

void CloseNative(NativeHandle& handle) {
    if (handle != kNoHandle) {
#ifdef _WIN32
        ::CloseHandle(handle);
#else
        ::close(handle);
#endif
        handle = kNoHandle;
    }
}

// One pipe, both ends the parent's until one is handed to the child. On Windows it is an anonymous pipe of
// CreatePipe, both ends synchronous handles as the C runtime of a console program wants them (the pipes
// Boost.Process makes of its own are overlapped on both ends).
struct Pipe {
    NativeHandle read = kNoHandle;
    NativeHandle write = kNoHandle;
};

bool MakePipe(Pipe& pipe, std::string& fault) {
#ifdef _WIN32
    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    if (!::CreatePipe(&pipe.read, &pipe.write, &inherit, 0)) {
        fault = "CreatePipe failed with error " + std::to_string(::GetLastError());
        return false;
    }
#else
    int ends[2];
    if (::pipe(ends) != 0) {
        fault = "pipe failed: " + SystemErrorText();
        return false;
    }
    pipe.read = ends[0];
    pipe.write = ends[1];
#endif
    return true;
}

// The end the parent keeps is not for the child to inherit.
bool KeepToParent(const NativeHandle handle, std::string& fault) {
#ifdef _WIN32
    if (!::SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0)) {
        fault = "SetHandleInformation failed with error " + std::to_string(::GetLastError());
        return false;
    }
#else
    if (::fcntl(handle, F_SETFD, FD_CLOEXEC) == -1) {
        fault = "fcntl failed: " + SystemErrorText();
        return false;
    }
#endif
    return true;
}

// What one pipe of the child delivered.
class Capture {
public:
    void Append(const char* const data, const std::size_t size) {
        std::lock_guard<std::mutex> lock(mutex_);
        text_.append(data, size);
        signal_.notify_all();
    }

    void Close() {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
        signal_.notify_all();
    }

    std::string Text() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return text_;
    }

    // Waits for `lines` line breaks; false when the pipe closed or the time passed first.
    bool WaitForLines(const std::size_t lines, const Clock::duration limit) {
        std::unique_lock<std::mutex> lock(mutex_);
        return signal_.wait_for(lock, limit, [&] { return closed_ || LineCount() >= lines; }) && LineCount() >= lines;
    }

private:
    std::size_t LineCount() const {
        return static_cast<std::size_t>(std::count(text_.begin(), text_.end(), '\n'));
    }

    mutable std::mutex mutex_;
    std::condition_variable signal_;
    std::string text_;
    bool closed_ = false;
};

void ReadToEnd(const NativeHandle handle, Capture& capture) {
    char buffer[8192];
    for (;;) {
        const long got = ReadSome(handle, buffer, sizeof buffer);
        if (got <= 0) {
            break;
        }
        capture.Append(buffer, static_cast<std::size_t>(got));
    }
    capture.Close();
}

// One child with its three standard streams on pipes of ours. Its bytes come out as they were written: no
// end-of-line translation, no character set.
class Child {
public:
    Child() = default;
    ~Child() {
        if (process_ != nullptr) {
            if (process_->running(systemError_)) {
                process_->terminate(systemError_);
            }
            (void)process_->wait();
        }
        JoinReaders();
        CloseNative(input_.read);
        CloseNative(input_.write);
        CloseNative(output_.read);
        CloseNative(output_.write);
        CloseNative(errors_.read);
        CloseNative(errors_.write);
    }

    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    // How a child is started beyond its words: a file on its stdin in place of a pipe (what a shell's `<`
    // gives), a file for its stdout in place of a pipe (what a shell's `>` gives), and a directory to start in.
    struct StartOptions {
        const fs::path* inputFile = nullptr;
        const fs::path* outputFile = nullptr;
        const fs::path* workingDirectory = nullptr;
    };

    // False, with `fault`, when the program cannot be started (nothing is left running then).
    // (The default names every member: inside the class, a `{}` would need the members' own initializers,
    // which AppleClang refuses here and MSVC does not.)
    bool Start(const fs::path& exe, const std::vector<Argument>& arguments, std::string& fault,
               const StartOptions& options = {nullptr, nullptr, nullptr}) {
        if (!MakeInput(options.inputFile, fault) || !MakeOutput(options.outputFile, fault) ||
            !MakePipe(errors_, fault) || !KeepToParent(errors_.read, fault)) {
            return false;
        }
        try {
            const auto launch = [&](auto&&... initializers) {
                process_ = std::make_unique<process::process>(
                    io_, process::filesystem::path(exe.native()), arguments,
                    std::forward<decltype(initializers)>(initializers)...);
            };
            // (Boost.Process has its own filesystem::path here, made from the native spelling.)
#ifdef _WIN32
            if (options.workingDirectory != nullptr) {
                launch(process::process_stdio{input_.read, output_.write, errors_.write}, NoConsoleWindow{},
                       process::process_start_dir(process::filesystem::path(options.workingDirectory->native())));
            } else {
                launch(process::process_stdio{input_.read, output_.write, errors_.write}, NoConsoleWindow{});
            }
#else
            if (options.workingDirectory != nullptr) {
                launch(process::process_stdio{input_.read, output_.write, errors_.write},
                       process::process_start_dir(process::filesystem::path(options.workingDirectory->native())));
            } else {
                launch(process::process_stdio{input_.read, output_.write, errors_.write});
            }
#endif
        } catch (const std::exception& error) {
            fault = "cannot start " + Utf8(exe) + ": " + error.what();
            return false;
        }
        // The child's ends are the child's now.
        CloseNative(input_.read);
        CloseNative(output_.write);
        CloseNative(errors_.write);
        if (output_.read != kNoHandle) {  // stdout on a pipe: read it; on a file, the file holds it
            outReader_ = std::thread(ReadToEnd, output_.read, std::ref(out_));
        }
        errReader_ = std::thread(ReadToEnd, errors_.read, std::ref(err_));
        return true;
    }

    // Bytes to the child's stdin. False when the child is gone or the pipe failed.
    bool Write(const std::string_view bytes, std::string& fault) {
        std::size_t at = 0U;
        while (at < bytes.size()) {
            const std::size_t chunk = std::min<std::size_t>(bytes.size() - at, 64U * 1024U);
            if (!WriteSome(input_.write, bytes.data() + at, chunk)) {
                fault = "the child's stdin took no more bytes";
                return false;
            }
            at += chunk;
        }
        return true;
    }

    // Tells the child its input has ended. Whoever writes closes, and nobody else while it does.
    void CloseInput() { CloseNative(input_.write); }

    Capture& Out() { return out_; }
    Capture& Err() { return err_; }

    // Waits for the end, for at most `limit`; a child still running then is ended. False at the limit.
    // Whoever wrote closes the input before.
    bool Wait(const Clock::duration limit) {
        if (process_ == nullptr) {
            return true;
        }
        std::atomic<bool> done{false};
        std::thread waiter([this, &done] {
            exit_ = process_->wait();
            done.store(true, std::memory_order_release);
        });
        const Clock::time_point until = Clock::now() + limit;
        while (!done.load(std::memory_order_acquire) && Clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const bool ended = done.load(std::memory_order_acquire);
        if (!ended) {
            // Through the system, not through the object: the waiter is in the object.
#ifdef _WIN32
            (void)::TerminateProcess(process_->native_handle(), 1U);
#else
            (void)::kill(static_cast<pid_t>(process_->id()), SIGKILL);
#endif
        }
        waiter.join();
        JoinReaders();
        return ended;
    }

    int ExitCode() const { return exit_; }

private:
    // The child's stdin: the file, or a pipe of ours whose writing end stays ours.
    bool MakeInput(const fs::path* file, std::string& fault) {
        return file != nullptr ? OpenInput(*file, fault)
                               : MakePipe(input_, fault) && KeepToParent(input_.write, fault);
    }

    // The child's stdout: the file, emptied as a shell's `>` empties it, or a pipe of ours.
    bool MakeOutput(const fs::path* file, std::string& fault) {
        if (file == nullptr) {
            return MakePipe(output_, fault) && KeepToParent(output_.read, fault);
        }
#ifdef _WIN32
        SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        output_.write = ::CreateFileW(file->c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
        if (output_.write == INVALID_HANDLE_VALUE) {
            output_.write = kNoHandle;
            fault = "cannot open " + Utf8(*file) + " for the child's stdout: error " + std::to_string(::GetLastError());
            return false;
        }
#else
        output_.write = ::open(file->c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (output_.write < 0) {
            fault = "cannot open " + Utf8(*file) + " for the child's stdout: " + SystemErrorText();
            return false;
        }
#endif
        return true;
    }

    // A file for the child's stdin, as a shell's `<` gives one: read-only, inheritable, and shared as the
    // shell shares it, so that the child may open it for writing too. That is what some cases are about.
    bool OpenInput(const fs::path& path, std::string& fault) {
#ifdef _WIN32
        SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        input_.read = ::CreateFileW(path.c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inherit, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
        if (input_.read == INVALID_HANDLE_VALUE) {
            input_.read = kNoHandle;
            fault = "cannot open " + Utf8(path) + " for the child's stdin: error " + std::to_string(::GetLastError());
            return false;
        }
#else
        input_.read = ::open(path.c_str(), O_RDONLY);
        if (input_.read < 0) {
            fault = "cannot open " + Utf8(path) + " for the child's stdin: " + SystemErrorText();
            return false;
        }
#endif
        return true;
    }

    void JoinReaders() {
        if (outReader_.joinable()) {
            outReader_.join();
        }
        if (errReader_.joinable()) {
            errReader_.join();
        }
    }

    boost::asio::io_context io_;  // before the process: the process holds its executor
    std::unique_ptr<process::process> process_;
    Pipe input_;
    Pipe output_;
    Pipe errors_;
    Capture out_;
    Capture err_;
    std::thread outReader_;
    std::thread errReader_;
    boost::system::error_code systemError_;
    int exit_ = -1;
};

// What one run of a program left behind.
struct Outcome {
    bool started = false;
    std::string fault;  // why it could not be started
    bool ended = true;  // false: it was still running at the limit and was ended
    int exit = -1;
    std::string out;
    std::string err;
};

std::string Describe(const Outcome& outcome) {
    std::string text = "exit " + std::to_string(outcome.exit) + (outcome.ended ? "" : " (it was ended at the limit)");
    if (!outcome.started) {
        return text + ": " + outcome.fault;
    }
    return text + "\n  stdout:\n" + outcome.out + "\n  stderr:\n" + outcome.err;
}

// Runs a program to its end. `input` goes on its stdin through a pipe, all of it written while the answers
// are read, unless `options.inputFile` puts a file there; the rest is `Child::StartOptions`.
Outcome RunProgram(const fs::path& exe, const std::vector<std::string>& words, const std::string& input,
                   const Clock::duration limit, const Child::StartOptions& options = {}) {
    Outcome outcome;
    Child child;
    if (!child.Start(exe, Arguments(words), outcome.fault, options)) {
        return outcome;
    }
    outcome.started = true;
    std::string writeFault;
    std::thread writer;
    if (options.inputFile == nullptr) {
        writer = std::thread([&] {
            (void)child.Write(input, writeFault);
            child.CloseInput();
        });
    }
    outcome.ended = child.Wait(limit);
    if (writer.joinable()) {
        writer.join();
    }
    outcome.exit = child.ExitCode();
    outcome.out = child.Out().Text();
    outcome.err = child.Err().Text();
    return outcome;
}

// ---- what the cases need besides -----------------------------------------------------------------------------

const fs::path g_evalBin = FromUtf8(TSUMEGO_EVAL_BIN);
const fs::path g_sourceDir = FromUtf8(TSUMEGO_SOURCE_DIR);
const fs::path g_standInBin = FromUtf8(TSUMEGO_STANDIN_BIN);
const fs::path g_fixture = g_sourceDir / "tests" / "fixtures" / "corner_two_eyes.jsonl";

// The manifest of the platform: the one TSUMEGO_LIVE_MANIFEST names (a relative one is looked up under the
// source tree first), else engine_manifest.<os>.json of the source tree when it has one.
std::optional<fs::path> PlatformManifest() {
    const std::string named = EnvironmentVariable("TSUMEGO_LIVE_MANIFEST");
    if (!named.empty()) {
        fs::path path = FromUtf8(named);
        if (path.is_relative() && fs::exists(g_sourceDir / path)) {
            path = g_sourceDir / path;
        }
        return path;
    }
#ifdef TSUMEGO_PLATFORM_MANIFEST
    return FromUtf8(TSUMEGO_PLATFORM_MANIFEST);
#else
    return std::nullopt;
#endif
}

// ---- the stand-in engine -------------------------------------------------------------------------------------

constexpr std::string_view kStandInModel = "stand-in model: nothing is ever asked of it\n";

std::string StandInConfigName(const std::string& behaviour, const std::string& variant) {
    return "analysis." + behaviour + (variant.empty() ? std::string() : "." + variant) + ".cfg";
}

// The stand-in engine's files, made once per run of the program and removed at its end.
//
// One root holds the executable (a copy of tsumego-eval-stand-in) and a model file of one line, under the
// names the manifest locks. A config per behaviour and variant names in its first line what the engine is
// to do; a manifest per config is the platform's with the hashes of the executable, the model and that
// config, and hashed as itself.
class StandInEngine {
public:
    // What --manifest is given, the root it is resolved in, the engine's files in it, and the file the engine
    // writes when it starts.
    struct Files {
        fs::path manifest;
        fs::path marker;
        fs::path root;
        fs::path executable;
        fs::path model;
        fs::path config;
    };

    // `variant` gives the stand-in a config of its own, and with it a marker no other case has written.
    static Files FilesFor(const std::string& behaviour, const std::string& variant = {}) {
        const std::string config = StandInConfigName(behaviour, variant);
        const fs::path manifest = Manifest(config, behaviour);
        return {manifest, Held_().root / FromUtf8(config + ".started"), Held_().root, Held_().executable, Held_().model,
                Held_().root / FromUtf8(config)};
    }

    // Points $TSUMEGO_ENGINE_ROOT at the stand-in's root for as long as what is returned is held.
    static std::unique_ptr<EnvironmentRestore> UseRoot() {
        return std::make_unique<EnvironmentRestore>("TSUMEGO_ENGINE_ROOT", Utf8(Held_().root));
    }

private:
    struct Held {
        std::mutex mutex;
        fs::path root;
        fs::path executable;
        fs::path model;
        std::map<std::string, fs::path> manifests;
    };

    static Held& Held_() {
        static Held held;
        return held;
    }

    static fs::path Manifest(const std::string& config, const std::string& behaviour) {
        std::lock_guard<std::mutex> lock(Held_().mutex);
        if (const auto found = Held_().manifests.find(config); found != Held_().manifests.end()) {
            return found->second;
        }
        std::string fault;
        const std::optional<fs::path> manifest = Build(config, behaviour, fault);
        if (!manifest.has_value()) {
            ADD_FAILURE() << "the stand-in engine could not be made: " << fault;
            return {};
        }
        Held_().manifests.emplace(config, *manifest);
        return *manifest;
    }

    static std::optional<fs::path> Build(const std::string& config, const std::string& behaviour, std::string& fault) {
        try {
            const std::optional<fs::path> base = PlatformManifest();
            if (!base.has_value()) {
                fault = "there is no engine_manifest.<os>.json to derive the stand-in's manifest from";
                return std::nullopt;
            }
            const std::optional<std::string> baseText = ReadFile(*base);
            if (!baseText.has_value()) {
                fault = "cannot read " + Utf8(*base);
                return std::nullopt;
            }
            const json platform = json::parse(*baseText);
            // The manifest locks the names: katago.exe on Windows and katago elsewhere, and the model as
            // <model.name>.bin.gz. They stay; what they name is the stand-in's.
            const fs::path executableFile = FromUtf8(platform.at("engine").at("executable_file").get<std::string>());
            const fs::path modelFile = FromUtf8(platform.at("model").at("file").get<std::string>());
            if (Held_().root.empty()) {
                Held_().root = fs::temp_directory_path() /
                               ("tsumego_eval_cli_stand_in_" + std::to_string(CurrentProcessId()));
                std::error_code error;
                fs::remove_all(Held_().root, error);
                fs::create_directories(Held_().root / "engine");
                fs::create_directories(Held_().root / "model");
                fs::copy_file(g_standInBin, Held_().root / "engine" / executableFile);
                Held_().executable = Held_().root / "engine" / executableFile;
                Held_().model = Held_().root / "model" / modelFile;
                WriteFile(Held_().model, kStandInModel);
                std::atexit(Remove);
            }
            const std::string platformConfig = platform.at("analysis_config").at("file").get<std::string>();
            const std::optional<std::string> configText = ReadFile(base->parent_path() / FromUtf8(platformConfig));
            if (!configText.has_value()) {
                fault = "cannot read the platform's analysis config " + platformConfig;
                return std::nullopt;
            }
            // The platform's config as it is, behind the line that names the behaviour.
            const std::string text = "# tsumego-eval stand-in: " + behaviour + "\n" + *configText;
            WriteFile(Held_().root / FromUtf8(config), text);
            json made = platform;
            made["created_by"] = "eval_cli_test";
            made["notes"] = "the platform's engine manifest with a stand-in engine (tests/service/eval_cli_test.cpp)";
            made["engine"]["executable_sha256"] = Sha256File(Held_().root / "engine" / executableFile);
            made["model"]["sha256"] = Sha256(kStandInModel);
            made["model"]["bytes"] = kStandInModel.size();
            made["analysis_config"]["file"] = config;
            made["analysis_config"]["sha256"] = Sha256(text);
            made.erase("manifest_sha256");
            std::string canonical;
            if (!CanonicalJsonText(made, canonical)) {
                fault = "the platform manifest holds a non-finite number";
                return std::nullopt;
            }
            made["manifest_sha256"] = Sha256(canonical);
            const fs::path manifest = Held_().root / FromUtf8("engine_manifest" + config.substr(std::string("analysis").size()));
            WriteFile(manifest, made.dump() + "\n");
            return manifest;
        } catch (const std::exception& error) {
            fault = error.what();
            return std::nullopt;
        }
    }

    static void Remove() {
        std::error_code error;
        fs::remove_all(Held_().root, error);
    }
};

// ---- the fixture --------------------------------------------------------------------------------------------

class EvalCliTest : public ::testing::Test {
protected:
    // One directory per case: a passing case removes its own, a failing one leaves it for inspection.
    void SetUp() override {
        directory_ = fs::temp_directory_path() /
                     ("tsumego_eval_cli_test_" + std::to_string(CurrentProcessId()) + "_" + std::to_string(++serial_));
        fs::create_directories(directory_);
    }

    void TearDown() override {
        if (HasFailure()) {
            std::fprintf(stderr, "the files of the failed case are in %s\n", Utf8(directory_).c_str());
            return;
        }
        std::error_code error;
        fs::remove_all(directory_, error);
    }

    // The command line, with `input` on its stdin.
    Outcome Run(const std::vector<std::string>& words, const std::string& input, const Clock::duration limit) const {
        return RunProgram(g_evalBin, words, input, limit);
    }

    // The stand-in engine behind the manifest, its root in force for the rest of the case.
    StandInEngine::Files UseStandIn(const std::string& behaviour, const std::string& variant = {}) {
        const StandInEngine::Files files = StandInEngine::FilesFor(behaviour, variant);
        engineRoot_ = StandInEngine::UseRoot();
        return files;
    }

    // The words of the command line for a manifest, with the traces file when one is wanted.
    static std::vector<std::string> WordsFor(const fs::path& manifest, const std::optional<fs::path>& traces = std::nullopt) {
        std::vector<std::string> words{"--manifest", Utf8(manifest)};
        if (traces.has_value()) {
            words.emplace_back("--out-traces");
            words.push_back(Utf8(*traces));
        }
        return words;
    }

    fs::path directory_;

private:
    inline static std::size_t serial_ = 0U;
    std::unique_ptr<EnvironmentRestore> engineRoot_;
};

// ---- the real engine -----------------------------------------------------------------------------------------

// The real engine behind the platform manifest, or why there is none.
struct Live {
    bool available = false;
    bool broken = false;  // the manifest cannot be read: a fault to fail on, not a machine to skip on
    fs::path manifest;
    std::string whyNot;
};

Live LiveEngine() {
    Live live;
    const std::optional<fs::path> path = PlatformManifest();
    if (!path.has_value()) {
        live.whyNot = "there is no engine_manifest.<os>.json for this platform in the source tree";
        return live;
    }
    live.manifest = *path;
    ManifestLoadOptions identity;
    identity.verification = ManifestVerification::kIdentity;
    const Expected<EngineManifest, EngineError> manifest = LoadEngineManifest(live.manifest, identity);
    if (!manifest) {
        live.broken = true;
        live.whyNot = "engine manifest " + Utf8(live.manifest) + " cannot be read: " + manifest.error().message;
        return live;
    }
    std::error_code error;
    if (!fs::is_regular_file(manifest->executable_path, error) ||
        !fs::is_regular_file(manifest->model_path, error) ||
        !fs::is_regular_file(manifest->analysis_config_path, error)) {
        live.whyNot = "the engine is not installed where the manifest looks (" + Utf8(manifest->engine_root) +
                      "): set TSUMEGO_ENGINE_ROOT to the directory it is installed in";
        return live;
    }
    live.available = true;
    return live;
}

// ---- reading back --------------------------------------------------------------------------------------------

// What verify_eval_output.py said.
struct Verification {
    bool ran = false;
    std::string whyNot;
    int exit = -1;
    std::string out;
    std::string err;
};

// Reads the summaries and the traces back, as the acceptance asks: the schema, and
// verify_trajectory_record against each trace's own problem.
Verification Verify(const fs::path& problems, const fs::path& summary, const std::optional<fs::path>& traces,
                    const fs::path& manifest, const bool requireReadback) {
    Verification verification;
    std::string python = EnvironmentVariable("TSUMEGO_PYTHON");
#ifdef TSUMEGO_PYTHON
    if (python.empty()) {
        python = TSUMEGO_PYTHON;
    }
#endif
    if (python.empty()) {
        verification.whyNot = "no Python interpreter: none was found when the test was configured, and"
                              " TSUMEGO_PYTHON is not set";
        return verification;
    }
    // Isolated (-I), and writing no bytecode into the source tree (-B): the script puts its own directory
    // on the path itself, for bench_common.
    std::vector<std::string> words{"-I",
                                   "-B",
                                   Utf8(g_sourceDir / "bench" / "scripts" / "verify_eval_output.py"),
                                   "--problems",
                                   Utf8(problems),
                                   "--summary",
                                   Utf8(summary),
                                   "--manifest",
                                   Utf8(manifest)};
    if (traces.has_value()) {
        words.emplace_back("--traces");
        words.push_back(Utf8(*traces));
    }
    if (requireReadback) {
        words.emplace_back("--require-problem-readback");
    }
    const Outcome outcome = RunProgram(FromUtf8(python), words, {}, kOneAnswer);
    if (!outcome.started) {
        verification.whyNot = "the interpreter could not be started: " + outcome.fault;
        return verification;
    }
    verification.ran = true;
    verification.exit = outcome.exit;
    verification.out = outcome.out;
    verification.err = outcome.ended ? outcome.err : Describe(outcome);
    return verification;
}

// A read-back that ran, found nothing wrong, and read every one of `problems` back with its problem.
void ExpectReadBack(const Verification& verification, const std::size_t problems) {
    ASSERT_TRUE(verification.ran) << "the traces were not read back: " << verification.whyNot;
    EXPECT_EQ(verification.exit, 0) << verification.out << verification.err;
    const std::vector<std::string> lines = SplitLines(verification.out);
    ASSERT_FALSE(lines.empty()) << verification.err;
    // The line it ends with says what it read.
    const std::string count = std::to_string(problems);
    EXPECT_TRUE(lines.back().starts_with("verify_eval_output: " + count + " problems, " + count + " summaries, " +
                                         count + " traces; " + count + " read back with their problem"))
        << lines.back();
}

// A read-back that ran and found nothing wrong, where some problems cannot be read by the bench reader.
void ExpectReadBackWherePossible(const Verification& verification, const std::size_t problems) {
    ASSERT_TRUE(verification.ran) << "the traces were not read back: " << verification.whyNot;
    EXPECT_EQ(verification.exit, 0) << verification.out << verification.err;
    const std::vector<std::string> lines = SplitLines(verification.out);
    ASSERT_FALSE(lines.empty()) << verification.err;
    const std::string count = std::to_string(problems);
    EXPECT_TRUE(lines.back().starts_with("verify_eval_output: " + count + " problems, " + count + " summaries, " +
                                         count + " traces; "))
        << lines.back();
}

// ---- summary lines -------------------------------------------------------------------------------------------

// What is wrong with a summary line for the problem `id`: it has to end with one of `stops` and to carry
// each of `fields` (a name, and its value as JSON text). Empty when nothing is.
std::string SummaryProblem(const std::string& line, const std::string_view id, const std::vector<std::string_view>& stops,
                           const std::vector<std::pair<std::string_view, std::string_view>>& fields = {}) {
    const json summary = json::parse(line, nullptr, false);
    if (!summary.is_object()) {
        return "it is not a JSON object: " + line;
    }
    const std::string who = summary.value("problem_id", std::string());
    if (std::string_view(who) != id) {
        return "it is the summary of " + who;
    }
    const std::string stop = summary.value("stop_reason", std::string());
    if (std::find(stops.begin(), stops.end(), stop) == stops.end()) {
        return "stop_reason is " + stop;
    }
    for (const auto& [name, value] : fields) {
        const std::string key(name);
        if (!summary.contains(key) || summary.at(key) != json::parse(std::string(value))) {
            return key + " is " + summary.value(key, json()).dump();
        }
    }
    return {};
}

// A deadline that falls while a query is in flight: framing alone takes about as long as this on the
// machine of the run, and a query of a hundred thousand visits is not answered in the rest.
std::uint32_t DeadlineJustAfterFraming(const TsumegoProblem& problem, const FramingConfig& framing) {
    const Clock::time_point begun = Clock::now();
    const auto root = EvaluateRootProblem(problem);
    if (root) {
        (void)FrameTsumegoProblem(problem, root->context, framing);
    }
    const auto framingMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begun).count();
    return static_cast<std::uint32_t>(framingMs) + 350U;
}

} // namespace

// ---- records of the fixture's board --------------------------------------------------------------------------

namespace {

// A record of a two-eyes board: its name, the board, and the members that follow (,"target_coord":"cb",...).
std::string OnTheBoard(const std::string_view name, const std::string& fields,
                       const std::string_view board = kTwoEyesSgf) {
    return "{" + Quoted("problem_id") + ":" + Quoted(name) + "," + Quoted("sgf") + ":" + Quoted(board) + fields + "}";
}

constexpr std::string_view kLiveSetup = R"JSON(,"target_coord":"cb","polarity":"kLive","history_origin":"kSetupPosition")JSON";

// The fixture's board with a comment in Chinese, as a problem file of this project carries them.
constexpr std::string_view kChineseComment = "黑先，已活";

std::string CommentedBoard() {
    std::string board = Text(kTwoEyesSgf);
    board.pop_back();
    return board + "C[" + Text(kChineseComment) + "])";
}

// What the traces hold on the latencies of a query, the schema's rule in the test's own words: on a
// cancelled query the two latencies of its result, both or neither; on any other query neither.
void ExpectLatencyPairRule(const std::string& traces) {
    for (const std::string& line : SplitLines(traces)) {
        const json trace = json::parse(line);
        for (const json& query : trace.at("query_diagnostics")) {
            SCOPED_TRACE(trace.at("problem_id").get<std::string>() + " " + query.at("query_id").get<std::string>());
            const json& dispatch = query.at("cancel_dispatch_ms");
            const json& confirm = query.at("stop_confirm_ms");
            EXPECT_EQ(dispatch.is_null(), confirm.is_null());
            if (query.at("completion_reason") != "cancelled") {
                EXPECT_TRUE(dispatch.is_null()) << query.dump();
            }
        }
    }
}

// Saves bytes as a file the read-back can be pointed at.
fs::path Save(const fs::path& directory, const char* const name, const std::string& bytes) {
    const fs::path path = directory / name;
    WriteFile(path, bytes);
    return path;
}

} // namespace

// ---- the command line without an engine ----------------------------------------------------------------------

TEST_F(EvalCliTest, HelpIsNotAnError) {
    for (const std::string& option : {"--help", "-h"}) {
        SCOPED_TRACE(option);
        const Outcome outcome = Run({option}, "", kStandInRun);
        ASSERT_TRUE(outcome.started) << outcome.fault;
        ASSERT_TRUE(outcome.ended) << Describe(outcome);
        EXPECT_EQ(outcome.exit, 0) << Describe(outcome);
        EXPECT_NE(outcome.out.find("--manifest"), std::string::npos) << outcome.out;
        EXPECT_NE(outcome.out.find("--out-traces"), std::string::npos) << outcome.out;
        EXPECT_EQ(outcome.out.find('\r'), std::string::npos) << "the help is written with LF only";
    }
}

TEST_F(EvalCliTest, AnArgumentFaultIsExitTwo) {
    const std::vector<std::vector<std::string>> faults = {
        {},                                                   // --manifest is required
        {"--out-traces", Utf8(directory_ / "traces.jsonl")},  // and not replaced by --out-traces
        {"--manifest"},                                       // without the file
        {"--manifest", Utf8(g_fixture), "--no-such-option"},  // an option there is not
        {"--manifest", Utf8(g_fixture), "a-word-that-is-no-option"},
        // A path that is no path is an error of the invocation, in either spelling: not a request for no
        // traces, and no manifest nobody named.
        {"--manifest", ""},
        {"--manifest", Utf8(g_fixture), "--out-traces", ""},
        {"--manifest", Utf8(g_fixture), "--out-traces="},
    };
    for (const std::vector<std::string>& words : faults) {
        std::string spelled;
        for (const std::string& word : words) {
            spelled += std::string(spelled.empty() ? "" : " ") + "\"" + word + "\"";
        }
        SCOPED_TRACE(spelled.empty() ? std::string("no argument at all") : spelled);
        const Outcome outcome = Run(words, OnTheBoard("never-read", Text(kLiveSetup)) + "\n", kStandInRun);
        ASSERT_TRUE(outcome.started) << outcome.fault;
        ASSERT_TRUE(outcome.ended) << Describe(outcome);
        EXPECT_EQ(outcome.exit, 2) << Describe(outcome);
        EXPECT_TRUE(outcome.out.empty()) << outcome.out;
        EXPECT_FALSE(outcome.err.empty());
    }
}

TEST_F(EvalCliTest, AnEmptyPathIsNoRequestForNothing) {
    // --out-traces omitted asks for no traces; given an empty path, it asks for nothing the command line
    // can write to. That is exit 2 before anything is read or started, and it says so; the manifest's empty
    // path is the same.
    const StandInEngine::Files standIn = UseStandIn("quiet", "empty-path");
    const std::string input = OnTheBoard("a", Text(kLiveSetup)) + "\n";
    const Outcome traces = Run(WordsFor(standIn.manifest, fs::path("")), input, kStandInRun);
    ASSERT_TRUE(traces.started) << traces.fault;
    ASSERT_TRUE(traces.ended) << Describe(traces);
    EXPECT_EQ(traces.exit, 2) << Describe(traces);
    EXPECT_TRUE(traces.out.empty()) << traces.out;
    EXPECT_NE(traces.err.find("tsumego-eval: --out-traces: the path is empty"), std::string::npos) << traces.err;
    const Outcome manifest = Run({"--manifest", ""}, input, kStandInRun);
    ASSERT_TRUE(manifest.started) << manifest.fault;
    ASSERT_TRUE(manifest.ended) << Describe(manifest);
    EXPECT_EQ(manifest.exit, 2) << Describe(manifest);
    EXPECT_TRUE(manifest.out.empty()) << manifest.out;
    EXPECT_NE(manifest.err.find("tsumego-eval: --manifest: the path is empty"), std::string::npos) << manifest.err;
    EXPECT_FALSE(fs::exists(standIn.marker)) << "an engine was started for an empty path";
    // The positive side: omitted, the option asks for no traces and the same input is answered.
    const Outcome omitted = Run(WordsFor(standIn.manifest), input, kStandInRun);
    ASSERT_TRUE(omitted.started) << omitted.fault;
    ASSERT_TRUE(omitted.ended) << Describe(omitted);
    EXPECT_EQ(omitted.exit, 0) << Describe(omitted);
    EXPECT_EQ(SplitLines(omitted.out).size(), 1U) << omitted.out;
    std::size_t files = 0U;
    for (const fs::directory_entry& entry : fs::directory_iterator(directory_)) {
        (void)entry;
        ++files;
    }
    EXPECT_EQ(files, 0U) << "an empty --out-traces wrote a file";
}

TEST_F(EvalCliTest, AManifestThatIsNotADocumentIsExitTwo) {
    const StandInEngine::Files standIn = UseStandIn("quiet", "documents");
    // No file by that name, under a path with blanks and Chinese characters.
    const fs::path missing = directory_ / FromUtf8("题 库") / FromUtf8("没有这份清单.json");
    // A file that is not JSON.
    const fs::path notJson = directory_ / "not-json.json";
    WriteFile(notJson, "not json\n");
    // The stand-in's manifest with one digit of its own hash changed.
    const std::optional<std::string> text = ReadFile(standIn.manifest);
    ASSERT_TRUE(text.has_value()) << Utf8(standIn.manifest);
    std::string tampered = *text;
    const std::size_t lastQuote = tampered.rfind('"');
    ASSERT_NE(lastQuote, std::string::npos);
    tampered[lastQuote - 1U] = tampered[lastQuote - 1U] == '0' ? '1' : '0';
    const fs::path changed = directory_ / "changed-manifest.json";
    WriteFile(changed, tampered);

    for (const fs::path& manifest : {missing, notJson, changed}) {
        SCOPED_TRACE(Utf8(manifest));
        const Outcome outcome = Run({"--manifest", Utf8(manifest)}, OnTheBoard("never-read", Text(kLiveSetup)) + "\n",
                                    kStandInRun);
        ASSERT_TRUE(outcome.started) << outcome.fault;
        ASSERT_TRUE(outcome.ended) << Describe(outcome);
        EXPECT_EQ(outcome.exit, 2) << Describe(outcome);
        EXPECT_TRUE(outcome.out.empty()) << outcome.out;
        // The path comes back as it was given, in UTF-8.
        EXPECT_NE(outcome.err.find("engine manifest " + Utf8(manifest)), std::string::npos) << outcome.err;
    }
    EXPECT_FALSE(fs::exists(standIn.marker)) << "an engine was started for a manifest that is not a document";
}

TEST_F(EvalCliTest, AnEngineFileThatDiffersFromTheManifestIsAConfigurationFault) {
    // The stand-in's root, copied, with the model changed after its manifest was written: the manifest no
    // longer describes what is there, which is a configuration fault (2), not an engine fault (1).
    const StandInEngine::Files standIn = UseStandIn("quiet", "changed-file");
    const fs::path copy = directory_ / "root";
    fs::copy(standIn.manifest.parent_path(), copy, fs::copy_options::recursive);
    WriteFile(copy / standIn.model.lexically_relative(standIn.root), "changed after the manifest was written\n");
    const EnvironmentRestore root("TSUMEGO_ENGINE_ROOT", Utf8(copy));
    const fs::path manifest = copy / standIn.manifest.filename();
    const Outcome outcome = Run({"--manifest", Utf8(manifest)}, OnTheBoard("never-read", Text(kLiveSetup)) + "\n",
                                kStandInRun);
    ASSERT_TRUE(outcome.started) << outcome.fault;
    ASSERT_TRUE(outcome.ended) << Describe(outcome);
    EXPECT_EQ(outcome.exit, 2) << Describe(outcome);
    EXPECT_NE(outcome.err.find("SHA-256 mismatch"), std::string::npos) << outcome.err;
    EXPECT_TRUE(outcome.out.empty()) << outcome.out;
    EXPECT_FALSE(fs::exists(copy / standIn.marker.filename()))
        << "an engine was started from a manifest that does not describe its files";
}

TEST_F(EvalCliTest, ATracesFileThatCannotBeOpenedIsExitOne) {
    const StandInEngine::Files standIn = UseStandIn("quiet", "traces-unwritable");
    // The directory does not exist: the command line makes none.
    const fs::path nowhere = directory_ / FromUtf8("no such 目录") / "traces.jsonl";
    const Outcome outcome = Run(WordsFor(standIn.manifest, nowhere), OnTheBoard("never-read", Text(kLiveSetup)) + "\n",
                                kStandInRun);
    ASSERT_TRUE(outcome.started) << outcome.fault;
    ASSERT_TRUE(outcome.ended) << Describe(outcome);
    EXPECT_EQ(outcome.exit, 1) << Describe(outcome);
    EXPECT_TRUE(outcome.out.empty()) << outcome.out;
    EXPECT_NE(outcome.err.find("cannot open --out-traces for writing: " + Utf8(nowhere)), std::string::npos)
        << outcome.err;
    EXPECT_FALSE(fs::exists(standIn.marker)) << "an engine was started before the traces file was opened";
}

// ---- the command line over the stand-in engine ---------------------------------------------------------------

TEST_F(EvalCliTest, ALineThatIsNotOneProblemEndsTheBatchWithTwoAndTheLinesBeforeItAreReported) {
    const StandInEngine::Files standIn = UseStandIn("quiet", "bad-third-line");
    const fs::path traces = directory_ / "traces.jsonl";
    const std::string bad =
        R"JSON({"problem_id":"third","sgf":"x","history_origin":"kSetupPosition","a key the schema does not know":1})JSON";
    const std::string input =
        OnTheBoard("first", Text(kLiveSetup)) + "\n" + OnTheBoard("second", Text(kLiveSetup)) + "\r\n" + bad + "\n" +
        OnTheBoard("fourth", Text(kLiveSetup)) + "\n";
    const Outcome outcome = Run(WordsFor(standIn.manifest, traces), input, kStandInRun);
    ASSERT_TRUE(outcome.started) << outcome.fault;
    ASSERT_TRUE(outcome.ended) << Describe(outcome);
    EXPECT_EQ(outcome.exit, 2) << Describe(outcome);
    const std::vector<std::string> lines = SplitLines(outcome.out);
    ASSERT_EQ(lines.size(), 2U) << outcome.out;
    EXPECT_EQ(SummaryProblem(lines[0], "first", {"kRuleTerminated"}), "");
    EXPECT_EQ(SummaryProblem(lines[1], "second", {"kRuleTerminated"}), "");
    EXPECT_EQ(outcome.out.find('\r'), std::string::npos) << "a CRLF line in gives an LF line out";
    EXPECT_NE(outcome.err.find("tsumego-eval: line 3: a key the schema does not know: "), std::string::npos)
        << outcome.err;
    // A summary that was printed has its trace on disk.
    const std::optional<std::string> written = ReadFile(traces);
    ASSERT_TRUE(written.has_value());
    EXPECT_EQ(SplitLines(*written).size(), 2U) << *written;
    EXPECT_TRUE(fs::exists(standIn.marker));
}

TEST_F(EvalCliTest, ABadFirstLineStartsNoEngine) {
    const StandInEngine::Files standIn = UseStandIn("quiet", "no-start");
    const fs::path traces = directory_ / "traces.jsonl";
    const Outcome outcome = Run(WordsFor(standIn.manifest, traces),
                                "{not json\n" + OnTheBoard("second", Text(kLiveSetup)) + "\n", kStandInRun);
    ASSERT_TRUE(outcome.started) << outcome.fault;
    ASSERT_TRUE(outcome.ended) << Describe(outcome);
    EXPECT_EQ(outcome.exit, 2) << Describe(outcome);
    EXPECT_TRUE(outcome.out.empty()) << outcome.out;
    EXPECT_NE(outcome.err.find("tsumego-eval: line 1: "), std::string::npos) << outcome.err;
    EXPECT_FALSE(fs::exists(standIn.marker)) << "the engine was started for a batch that ends at its first line";
    // The traces file was opened before the first line, and nothing was written to it.
    const std::optional<std::string> written = ReadFile(traces);
    ASSERT_TRUE(written.has_value());
    EXPECT_TRUE(written->empty()) << *written;
}

TEST_F(EvalCliTest, BytesThatAreNoProblemAreExitTwo) {
    const StandInEngine::Files standIn = UseStandIn("quiet", "bytes");
    struct Bad {
        std::string name;
        std::string bytes;
        std::string said;  // what stderr says, from "tsumego-eval: " on
    };
    const std::vector<Bad> bad = {
        {"a byte-order mark", std::string("\xEF\xBB\xBF") + OnTheBoard("a", Text(kLiveSetup)) + "\n", "line 1: "},
        {"a byte that is no UTF-8", "{\"problem_id\": \"a\xFF\", \"sgf\": \"x\"}\n", "line 1: "},
        {"an empty line", "\n", "line 1: "},
        {"blanks only", " \t \n", "line 1: "},
        {"not a number", "{\"problem_id\": \"a\", \"budget\": {\"timeout_ms\": NaN}}\n", "line 1: "},
        {"a number beyond every double", "{\"problem_id\": 1e999}\n", "line 1: "},
        {"a carriage return inside the record", "{\"problem_id\": \"a\rb\", \"sgf\": \"x\"}\n", "line 1: "},
        // A NUL byte: the JSON reader would stop there and take what stands before it for the whole record.
        {"a NUL byte and more after the record", OnTheBoard("a", Text(kLiveSetup)) + std::string("\0bogus", 6U) + "\n",
         "line 1: holds a NUL byte at offset " + std::to_string(OnTheBoard("a", Text(kLiveSetup)).size())},
        {"one carriage return", "\r", "line 1: is blank"},
        {"a line longer than a mebibyte", std::string(1024U * 1024U + 1U, 'a'), "line 1: is longer than 1048576 bytes"},
    };
    for (const Bad& entry : bad) {
        SCOPED_TRACE(entry.name);
        const Outcome outcome = Run(WordsFor(standIn.manifest), entry.bytes, kStandInRun);
        ASSERT_TRUE(outcome.started) << outcome.fault;
        ASSERT_TRUE(outcome.ended) << Describe(outcome);
        EXPECT_EQ(outcome.exit, 2) << Describe(outcome);
        EXPECT_TRUE(outcome.out.empty()) << outcome.out;
        EXPECT_NE(outcome.err.find("tsumego-eval: " + entry.said), std::string::npos) << outcome.err;
    }
    EXPECT_FALSE(fs::exists(standIn.marker)) << "an engine was started for bytes that are no problem";
}

TEST_F(EvalCliTest, AProblemIdTwiceIsExitTwo) {
    const StandInEngine::Files standIn = UseStandIn("quiet", "twice");
    const Outcome outcome = Run(WordsFor(standIn.manifest),
                                OnTheBoard("twice", Text(kLiveSetup)) + "\n" + OnTheBoard("twice", Text(kLiveSetup)) + "\n",
                                kStandInRun);
    ASSERT_TRUE(outcome.started) << outcome.fault;
    ASSERT_TRUE(outcome.ended) << Describe(outcome);
    EXPECT_EQ(outcome.exit, 2) << Describe(outcome);
    ASSERT_EQ(SplitLines(outcome.out).size(), 1U) << outcome.out;
    EXPECT_NE(outcome.err.find("tsumego-eval: line 2: problem_id: twice appears a second time"), std::string::npos)
        << outcome.err;
}

TEST_F(EvalCliTest, AnEmptyBatchIsCompleteOnceTheEngineIsUp) {
    // No byte at all is a batch of nothing: complete, once the configuration is proven by starting the
    // engine. (One line break is not an empty batch: it is a blank line, which is no problem: exit 2.)
    const StandInEngine::Files standIn = UseStandIn("quiet", "empty");
    const Outcome outcome = Run(WordsFor(standIn.manifest), "", kStandInRun);
    ASSERT_TRUE(outcome.started) << outcome.fault;
    ASSERT_TRUE(outcome.ended) << Describe(outcome);
    EXPECT_EQ(outcome.exit, 0) << Describe(outcome);
    EXPECT_TRUE(outcome.out.empty()) << outcome.out;
    EXPECT_TRUE(fs::exists(standIn.marker)) << "an empty batch is called complete only once the engine is up";
}

TEST_F(EvalCliTest, TheAnswersComeWhileStdinIsStillOpen) {
    // A caller that keeps stdin open while it reads: it hands over a line and waits for the answer before
    // the next. (A reader of stdin that waits for its whole buffer to fill would never be answered: this is
    // the one case that tells it from the command line's reader. Every other case closes stdin first.)
    const StandInEngine::Files standIn = UseStandIn("quiet", "stdin-open");
    const fs::path traces = directory_ / "traces.jsonl";
    Child child;
    std::string fault;
    ASSERT_TRUE(child.Start(g_evalBin, Arguments(WordsFor(standIn.manifest, traces)), fault)) << fault;
    std::string writeFault;
    ASSERT_TRUE(child.Write(OnTheBoard("first", Text(kLiveSetup)) + "\n", writeFault)) << writeFault;
    ASSERT_TRUE(child.Out().WaitForLines(1U, kOneAnswer))
        << "no answer came while stdin was still open\n"
        << child.Err().Text();
    // The trace of a summary that was printed is on disk already.
    const std::optional<std::string> firstTraces = ReadFile(traces);
    ASSERT_TRUE(firstTraces.has_value());
    EXPECT_EQ(SplitLines(*firstTraces).size(), 1U) << *firstTraces;
    ASSERT_TRUE(child.Write("  " + OnTheBoard("second", Text(kLiveSetup)) + "\r\n", writeFault)) << writeFault;
    ASSERT_TRUE(child.Out().WaitForLines(2U, kOneAnswer))
        << "no second answer came while stdin was still open\n"
        << child.Err().Text();
    child.CloseInput();
    ASSERT_TRUE(child.Wait(kStandInRun)) << "the command line did not end after its input did";
    EXPECT_EQ(child.ExitCode(), 0) << child.Err().Text();
    const std::vector<std::string> lines = SplitLines(child.Out().Text());
    ASSERT_EQ(lines.size(), 2U) << child.Out().Text();
    EXPECT_EQ(SummaryProblem(lines[0], "first", {"kRuleTerminated"}), "");
    EXPECT_EQ(SummaryProblem(lines[1], "second", {"kRuleTerminated"}), "");
    EXPECT_EQ(child.Out().Text().find('\r'), std::string::npos);
    EXPECT_EQ(SplitLines(ReadFile(traces).value()).size(), 2U);
}

TEST_F(EvalCliTest, ACarriageReturnThatNoLineBreakFollowsIsALineByte) {
    // A CR ends a line's break only where an LF follows it. A CR with no LF after it is a byte of the line:
    // a line of one CR is a blank line (exit 2, and numbered), not the end of an empty batch; and the record
    // before it has had its own break and was answered. What a later line gets wrong is reported at its own
    // number, after the records that were right.
    const StandInEngine::Files standIn = UseStandIn("quiet", "carriage-return");
    const std::string first = OnTheBoard("first", Text(kLiveSetup));
    const std::string second = OnTheBoard("second", Text(kLiveSetup));
    struct Bytes {
        std::string name;
        std::string input;
        int exit;
        std::size_t answered;  // summary lines on stdout
        std::string said;      // what stderr says, from "tsumego-eval: " on
    };
    const std::vector<Bytes> bytes = {
        {"one CR and nothing else", "\r", 2, 0U, "line 1: is blank"},
        {"a record, a break, and a CR", first + "\n\r", 2, 1U, "line 2: is blank"},
        {"a record, a break, and a CR that a break follows", first + "\n\r\n", 2, 1U, "line 2: is blank"},
        {"a record that ends in a CR and no break", first + "\r", 0, 1U, ""},
        {"a record that ends in CRLF", first + "\r\n", 0, 1U, ""},
        {"a record, a break, and a NUL", first + "\n" + second + std::string("\0bogus", 6U) + "\n", 2, 1U,
         "line 2: holds a NUL byte at offset " + std::to_string(second.size()) + ": a line is text"},
        {"a record, a break, and a word", first + "\nabc\n", 2, 1U, "line 2: is not JSON"},
        {"a record, a break, and no JSON", first + "\n{not json\n", 2, 1U, "line 2: is not JSON"},
    };
    for (const Bytes& entry : bytes) {
        SCOPED_TRACE(entry.name);
        const Outcome outcome = Run(WordsFor(standIn.manifest), entry.input, kStandInRun);
        ASSERT_TRUE(outcome.started) << outcome.fault;
        ASSERT_TRUE(outcome.ended) << Describe(outcome);
        EXPECT_EQ(outcome.exit, entry.exit) << Describe(outcome);
        const std::vector<std::string> lines = SplitLines(outcome.out);
        EXPECT_EQ(lines.size(), entry.answered) << outcome.out;
        if (entry.answered == 1U) {
            ASSERT_FALSE(lines.empty()) << outcome.out;
            EXPECT_EQ(SummaryProblem(lines[0], "first", {"kRuleTerminated"}), "");
        }
        if (entry.said.empty()) {
            EXPECT_TRUE(outcome.err.empty()) << outcome.err;
        } else {
            EXPECT_NE(outcome.err.find("tsumego-eval: " + entry.said), std::string::npos) << outcome.err;
        }
    }
    EXPECT_TRUE(fs::exists(standIn.marker)) << "a record that was read starts the engine";
}

TEST_F(EvalCliTest, AManifestReplacedUnderTheBatchIsAConfigurationFault) {
    // The manifest is read twice: as a document when the batch begins (the frozen budget is that one's),
    // and with its engine files hashed when the engine is started (the identity every trace carries is
    // that read's). A file that is another document by then is not one manifest: exit 2 before anything is
    // solved, so that no record carries the budget of one document under the identity of the other. An
    // empty batch, whose engine is started at its end, is held to the same.
    const StandInEngine::Files standIn = UseStandIn("quiet", "replaced");
    const std::optional<std::string> text = ReadFile(standIn.manifest);
    ASSERT_TRUE(text.has_value()) << Utf8(standIn.manifest);
    // The other document: the same with other notes, hashed as itself.
    const auto otherDocument = [&]() {
        json other = json::parse(*text);
        other["notes"] = "another document, put under the batch while it waited for its input";
        other.erase("manifest_sha256");
        std::string canonical;
        if (!CanonicalJsonText(other, canonical)) {
            throw std::runtime_error("the manifest holds a non-finite number");
        }
        other["manifest_sha256"] = Sha256(canonical);
        return other.dump() + "\n";
    };
    // It stands beside the analysis config it names, where the stand-in's own manifest does: the second
    // read, with the engine files, finds everything it looks for.
    const fs::path live = standIn.root / FromUtf8("engine_manifest.replaced.json");
    const std::string first = OnTheBoard("first", Text(kLiveSetup));
    const fs::path traces = directory_ / "traces.jsonl";
    for (const bool withALine : {true, false}) {
        SCOPED_TRACE(withALine ? "a problem after the replacement" : "an empty batch after the replacement");
        WriteFile(live, *text);
        fs::remove(traces);
        Child child;
        std::string fault;
        ASSERT_TRUE(child.Start(g_evalBin, Arguments(WordsFor(live, traces)), fault)) << fault;
        // The traces file is opened after the manifest was read as a document and before the first line:
        // once it is there, that read is over and the file may be replaced.
        const Clock::time_point until = Clock::now() + kOneAnswer;
        while (!fs::exists(traces) && Clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_TRUE(fs::exists(traces)) << "the traces file was not opened\n" << child.Err().Text();
        const std::string other = otherDocument();
        WriteFile(live, other);
        std::string writeFault;
        if (withALine) {
            ASSERT_TRUE(child.Write(first + "\n", writeFault)) << writeFault;
        }
        child.CloseInput();
        ASSERT_TRUE(child.Wait(kStandInRun)) << "the command line did not end\n" << child.Err().Text();
        EXPECT_EQ(child.ExitCode(), 2) << child.Out().Text() << child.Err().Text();
        EXPECT_TRUE(child.Out().Text().empty()) << "a record was reported under two manifests";
        const std::string said = child.Err().Text();
        const std::string otherIdentity = json::parse(other).at("manifest_sha256").get<std::string>();
        EXPECT_NE(said.find("tsumego-eval: engine manifest " + Utf8(live) + " changed under the batch: read as " +
                            json::parse(*text).at("manifest_sha256").get<std::string>()),
                  std::string::npos)
            << said;
        EXPECT_NE(said.find("and found as " + otherIdentity + " when the engine files were hashed"), std::string::npos)
            << said;
        // Nothing was written to the traces file, and no engine was started from the other document.
        EXPECT_EQ(ReadFile(traces).value_or(std::string("the traces file is gone")), "");
        EXPECT_FALSE(fs::exists(standIn.marker));
    }

    // A manifest replaced before the command line starts is simply its manifest: the batch runs on it.
    WriteFile(live, otherDocument());
    const Outcome whole = Run(WordsFor(live), first + "\n", kStandInRun);
    ASSERT_TRUE(whole.started) << whole.fault;
    ASSERT_TRUE(whole.ended) << Describe(whole);
    EXPECT_EQ(whole.exit, 0) << Describe(whole);
    EXPECT_EQ(SplitLines(whole.out).size(), 1U) << whole.out;
}

TEST_F(EvalCliTest, ATracesFileThatIsAFileTheBatchUsesIsExitTwoAndTheFileIsAsItWas) {
    // --out-traces is emptied as it is opened, before a line is read. So it is proven first to be no file
    // the batch uses: the input when it is a file, the output when it is one (the two would be written over
    // each other), the manifest, the analysis config, the engine, the model; by whichever path spells that
    // file, and through a hard link or a symbolic link to it. A clash is an error of the invocation (2): the
    // file's bytes are as they were, nothing is reported, and no engine is started.
    const StandInEngine::Files standIn = UseStandIn("quiet", "traces-clash");
    // The stand-in's root, copied into the case's directory and in force as the engine's root: every file
    // to protect is the case's own.
    const fs::path root = directory_ / "root";
    fs::copy(standIn.root, root, fs::copy_options::recursive);
    const EnvironmentRestore engineRoot("TSUMEGO_ENGINE_ROOT", Utf8(root));
    const auto inside = [&](const fs::path& path) { return root / path.lexically_relative(standIn.root); };
    const fs::path manifest = inside(standIn.manifest);
    const std::string input = OnTheBoard("a", Text(kLiveSetup)) + "\n";
    const fs::path problems = Save(directory_, "problems.jsonl", input);
    const fs::path output = directory_ / "stdout.jsonl";
    const fs::path marker = inside(standIn.marker);

    struct Clash {
        std::string name;
        fs::path traces;        // what --out-traces is given
        fs::path file;          // the file it names: its bytes must stay
        std::string what;       // how stderr calls it
        bool fromFile = false;  // the input is `file` itself, on the child's stdin
        bool toFile = false;    // the child's stdout goes to `file`, as a shell's `>` sends it
        bool relative = false;  // `traces` is relative to the case's directory
    };
    const fs::path hardLink = directory_ / "hard-link.json";
    const fs::path symbolicLink = directory_ / "symbolic-link.json";
    std::error_code error;
    fs::create_hard_link(manifest, hardLink, error);
    const bool hardLinked = !error;
    error.clear();
    fs::create_symlink(manifest, symbolicLink, error);
    const bool symbolicLinked = !error;
    if (!hardLinked || !symbolicLinked) {
        std::fprintf(stderr, "not made on this machine, so not run: %s%s (to %s)\n", hardLinked ? "" : "a hard link",
                     symbolicLinked ? "" : "a symbolic link", Utf8(manifest).c_str());
    }
    std::vector<Clash> clashes = {
        {"the input", problems, problems, "the input on stdin", true},
        {"the output", output, output, "the output on stdout", false, true},
        {"the manifest", manifest, manifest, "the manifest"},
        {"the manifest by a relative path", fs::path("root") / standIn.manifest.filename(), manifest, "the manifest", false, false, true},
        {"the analysis config", inside(standIn.config), inside(standIn.config), "the analysis config"},
        {"the engine", inside(standIn.executable), inside(standIn.executable), "the engine"},
        {"the model", inside(standIn.model), inside(standIn.model), "the model"},
    };
    if (hardLinked) {
        clashes.push_back({"a hard link to the manifest", hardLink, manifest, "the manifest"});
    }
    if (symbolicLinked) {
        clashes.push_back({"a symbolic link to the manifest", symbolicLink, manifest, "the manifest"});
    }
    for (const Clash& clash : clashes) {
        SCOPED_TRACE(clash.name);
        // A shell's `>` empties the file it sends the output to before the command line runs: what the
        // command line must leave is the file as that left it.
        if (clash.toFile) {
            WriteFile(clash.file, "");
        }
        const std::optional<std::string> before = ReadFile(clash.file);
        ASSERT_TRUE(before.has_value()) << Utf8(clash.file);
        const Child::StartOptions start{clash.fromFile ? &clash.file : nullptr,
                                        clash.toFile ? &clash.file : nullptr,
                                        clash.relative ? &directory_ : nullptr};
        const Outcome outcome = RunProgram(g_evalBin, WordsFor(manifest, clash.traces), input, kStandInRun, start);
        ASSERT_TRUE(outcome.started) << outcome.fault;
        ASSERT_TRUE(outcome.ended) << Describe(outcome);
        EXPECT_EQ(outcome.exit, 2) << Describe(outcome);
        EXPECT_EQ(ReadFile(clash.file).value_or(std::string("gone: ") + Utf8(clash.file)), *before)
            << "the file is not as it was\n"
            << outcome.out << outcome.err;
        EXPECT_NE(outcome.err.find("--out-traces " + Utf8(clash.traces) + " is " + clash.what), std::string::npos)
            << outcome.err;
        if (clash.toFile) {
            EXPECT_NE(outcome.err.find("the summaries and the traces would be written over each other"),
                      std::string::npos)
                << outcome.err;
        } else {
            EXPECT_NE(outcome.err.find("it would be emptied before the batch has read it"), std::string::npos)
                << outcome.err;
        }
        // Nothing was reported: neither on stdout nor in the traces file.
        EXPECT_TRUE(outcome.out.empty()) << outcome.out;
    }
    EXPECT_FALSE(fs::exists(marker)) << "an engine was started while --out-traces was a file the batch uses";

    // What is none of these is emptied and written, as before: a file that was there and is nobody's...
    const fs::path unrelated = Save(directory_, "unrelated.txt", "something else was here\n");
    Outcome control = Run(WordsFor(manifest, unrelated), input, kStandInRun);
    ASSERT_TRUE(control.started) << control.fault;
    ASSERT_TRUE(control.ended) << Describe(control);
    EXPECT_EQ(control.exit, 0) << Describe(control);
    const std::optional<std::string> written = ReadFile(unrelated);
    ASSERT_TRUE(written.has_value());
    EXPECT_EQ(SplitLines(*written).size(), 1U) << *written;
    EXPECT_EQ(written->find("something else was here"), std::string::npos) << *written;
    // ...the problem file itself when its input came through a pipe: stdin is not that file then...
    const fs::path copy = Save(directory_, "problems-copy.jsonl", input);
    control = Run(WordsFor(manifest, copy), input, kStandInRun);
    ASSERT_TRUE(control.started) << control.fault;
    ASSERT_TRUE(control.ended) << Describe(control);
    EXPECT_EQ(control.exit, 0) << Describe(control);
    ASSERT_TRUE(ReadFile(copy).has_value());
    EXPECT_EQ(SplitLines(*ReadFile(copy)).size(), 1U) << *ReadFile(copy);
    // ...and the output file, when the traces go elsewhere: each holds what it is for.
    const fs::path redirectedTraces = directory_ / "traces.jsonl";
    control = RunProgram(g_evalBin, WordsFor(manifest, redirectedTraces), input, kStandInRun,
                         Child::StartOptions{nullptr, &output, nullptr});
    ASSERT_TRUE(control.started) << control.fault;
    ASSERT_TRUE(control.ended) << Describe(control);
    EXPECT_EQ(control.exit, 0) << Describe(control) << *ReadFile(output);
    ASSERT_EQ(SplitLines(*ReadFile(output)).size(), 1U) << *ReadFile(output);
    EXPECT_NE(ReadFile(output)->find("\"problem_id\":\"a\""), std::string::npos) << *ReadFile(output);
    ASSERT_TRUE(ReadFile(redirectedTraces).has_value());
    EXPECT_EQ(SplitLines(*ReadFile(redirectedTraces)).size(), 1U) << *ReadFile(redirectedTraces);
    EXPECT_TRUE(fs::exists(marker));
}

namespace {

// A problem of the batch: its record, and what its solve may end with and has to carry.
struct Row {
    std::string record;
    std::string_view id;
    std::vector<std::string_view> stops{};  // the solve may end with one of these
    std::vector<std::pair<std::string_view, std::string_view>> fields{};  // and carries these (the value as JSON)
    const char* lineBreak = "\n";  // what ends the line in the input
};

} // namespace

TEST_F(EvalCliTest, APathWithBlanksAndChineseCharactersIsOnePath) {
    const StandInEngine::Files standIn = UseStandIn("quiet", "path");
    const fs::path folder = directory_ / FromUtf8("题 目 空格");
    fs::create_directories(folder);
    const fs::path traces = folder / FromUtf8("轨迹 traces.jsonl");
    // A record with a comment in Chinese, with blanks around it, on a CRLF line; then a last line without
    // a break. Both are read: they are settled by rule.
    const std::string input = "  " + OnTheBoard("commented", Text(kLiveSetup), CommentedBoard()) + "\r\n" +
                              OnTheBoard("plain", Text(kLiveSetup));
    const Outcome outcome = Run(WordsFor(standIn.manifest, traces), input, kStandInRun);
    ASSERT_TRUE(outcome.started) << outcome.fault;
    ASSERT_TRUE(outcome.ended) << Describe(outcome);
    EXPECT_EQ(outcome.exit, 0) << Describe(outcome);
    const std::vector<std::string> lines = SplitLines(outcome.out);
    ASSERT_EQ(lines.size(), 2U) << outcome.out;
    EXPECT_EQ(SummaryProblem(lines[0], "commented", {"kRuleTerminated"}), "");
    EXPECT_EQ(SummaryProblem(lines[1], "plain", {"kRuleTerminated"}), "");
    EXPECT_EQ(outcome.out.find('\r'), std::string::npos);
    // The traces are where the path says, blanks and Chinese characters and all.
    const std::optional<std::string> written = ReadFile(traces);
    ASSERT_TRUE(written.has_value()) << Utf8(traces);
    EXPECT_EQ(SplitLines(*written).size(), 2U) << *written;
    ExpectLatencyPairRule(*written);

    // A path that cannot be written comes back in a message, as it was given.
    const fs::path nowhere = folder / FromUtf8("没有这个目录") / "traces.jsonl";
    const Outcome refused = Run(WordsFor(standIn.manifest, nowhere), input, kStandInRun);
    ASSERT_TRUE(refused.started) << refused.fault;
    ASSERT_TRUE(refused.ended) << Describe(refused);
    EXPECT_EQ(refused.exit, 1) << Describe(refused);
    EXPECT_NE(refused.err.find("cannot open --out-traces for writing: " + Utf8(nowhere)), std::string::npos)
        << refused.err;

    // Without --out-traces the same lines come out and no file is written.
    const Outcome bare = Run(WordsFor(standIn.manifest), input, kStandInRun);
    ASSERT_TRUE(bare.started) << bare.fault;
    ASSERT_TRUE(bare.ended) << Describe(bare);
    EXPECT_EQ(bare.exit, 0) << Describe(bare);
    EXPECT_EQ(bare.out, outcome.out);
    std::size_t files = 0U;
    for (const fs::directory_entry& entry : fs::directory_iterator(folder)) {
        (void)entry;
        ++files;
    }
    EXPECT_EQ(files, 1U);
}

TEST_F(EvalCliTest, AnEngineThatDiesAtStartIsExitOne) {
    const StandInEngine::Files standIn = UseStandIn("exit-at-start");
    const fs::path traces = directory_ / "traces.jsonl";
    const Outcome outcome = Run(WordsFor(standIn.manifest, traces), TwoEyes("a") + "\n", kStandInRun);
    ASSERT_TRUE(outcome.started) << outcome.fault;
    ASSERT_TRUE(outcome.ended) << Describe(outcome);
    EXPECT_EQ(outcome.exit, 1) << Describe(outcome);
    EXPECT_TRUE(outcome.out.empty()) << outcome.out;  // no summary without an engine
    EXPECT_NE(outcome.err.find("tsumego-eval: "), std::string::npos) << outcome.err;
    // The engine's own exit code is named.
    EXPECT_NE(outcome.err.find("code 3"), std::string::npos) << outcome.err;
    EXPECT_TRUE(fs::exists(standIn.marker));
}

TEST_F(EvalCliTest, AnEngineThatDiesOnAQueryCostsItsProblemTheAnswerAndTheBatchTheExitCode) {
    const StandInEngine::Files standIn = UseStandIn("exit-on-query");
    const fs::path traces = directory_ / "traces.jsonl";
    const std::string input = TwoEyes("settled-first") + "\n" + WithBudget(ReachingTheEngine("needs-the-engine"), R"({"timeout_ms":60000})") + "\n" +
                              TwoEyes("settled-last") + "\n";
    const Outcome outcome = Run(WordsFor(standIn.manifest, traces), input, kStandInRun);
    ASSERT_TRUE(outcome.started) << outcome.fault;
    ASSERT_TRUE(outcome.ended) << Describe(outcome);
    EXPECT_EQ(outcome.exit, 1) << Describe(outcome);
    // A line for every problem: the batch went on to its end.
    const std::vector<std::string> lines = SplitLines(outcome.out);
    ASSERT_EQ(lines.size(), 3U) << outcome.out;
    EXPECT_EQ(SummaryProblem(lines[0], "settled-first", {"kRuleTerminated"}), "");
    EXPECT_EQ(SummaryProblem(lines[1], "needs-the-engine", {"kEngineError"},
                             {{"best_status", "\"kUnknown\""}, {"evidence_level", "\"kUnresolved\""}}),
              "");
    EXPECT_EQ(SummaryProblem(lines[2], "settled-last", {"kRuleTerminated"}), "");
    // The problem it happened to is named, and so is the count at the end.
    EXPECT_NE(outcome.err.find("needs-the-engine: the engine failed: "), std::string::npos) << outcome.err;
    EXPECT_NE(outcome.err.find("1 of 3 problems ended with stop_reason kEngineError"), std::string::npos)
        << outcome.err;
    const std::optional<std::string> written = ReadFile(traces);
    ASSERT_TRUE(written.has_value());
    EXPECT_EQ(SplitLines(*written).size(), 3U) << *written;
    ExpectLatencyPairRule(*written);
    // Read back against the manifest the command line was given.
    const Verification verification = Verify(Save(directory_, "problems.jsonl", input),
                                             Save(directory_, "summary.jsonl", outcome.out), traces, standIn.manifest, true);
    ExpectReadBack(verification, 3U);
}

// ---- the command line over the real engine -------------------------------------------------------------------

TEST_F(EvalCliTest, TheFixtureIsTheAcceptanceCommand) {
    const Live live = LiveEngine();
    if (!live.available) {
        if (live.broken) {
            FAIL() << live.whyNot;
        }
        GTEST_SKIP() << live.whyNot;
    }
    const std::optional<std::string> fixture = ReadFile(g_fixture);
    ASSERT_TRUE(fixture.has_value()) << Utf8(g_fixture);
    const fs::path traces = directory_ / "traces.jsonl";
    // The command of task.md, with absolute paths: --manifest … --out-traces … < corner_two_eyes.jsonl
    const Outcome outcome = Run(WordsFor(live.manifest, traces), *fixture, kLiveRun);
    ASSERT_TRUE(outcome.started) << outcome.fault;
    ASSERT_TRUE(outcome.ended) << Describe(outcome);
    EXPECT_EQ(outcome.exit, 0) << Describe(outcome);
    // The design document's summary, byte for byte, and nothing else.
    EXPECT_EQ(outcome.out, Text(kDesignSummary) + "\n");
    const std::optional<std::string> written = ReadFile(traces);
    ASSERT_TRUE(written.has_value());
    EXPECT_EQ(SplitLines(*written).size(), 1U) << *written;
    EXPECT_EQ(written->find('\r'), std::string::npos);
    ExpectLatencyPairRule(*written);
    // Read back with its problem.
    const Verification verification = Verify(g_fixture, Save(directory_, "summary.jsonl", outcome.out), traces,
                                             live.manifest, true);
    ExpectReadBack(verification, 1U);
}

TEST_F(EvalCliTest, HistoryFaultsEarlyEndsAndBudgetsInOneBatchAreReadBack) {
    const Live live = LiveEngine();
    if (!live.available) {
        if (live.broken) {
            FAIL() << live.whyNot;
        }
        GTEST_SKIP() << live.whyNot;
    }
    // A deadline that falls on a query in flight: just after the framing, under the manifest's own framing.
    const Expected<ImportedProblem, ProblemImportError> enclosed = ImportProblemJsonLine(ReachingTheEngine("x"));
    ASSERT_TRUE(enclosed.has_value()) << enclosed.error().field << ": " << enclosed.error().reason;
    ManifestLoadOptions identity;
    identity.verification = ManifestVerification::kIdentity;
    const Expected<EngineManifest, EngineError> manifest = LoadEngineManifest(live.manifest, identity);
    ASSERT_TRUE(manifest.has_value()) << manifest.error().message;
    const std::uint32_t justAfterFraming =
        DeadlineJustAfterFraming(enclosed->problem, SolverServiceConfig::FromManifest(*manifest).framing_config);
    ASSERT_GE(justAfterFraming, 1U);

    const std::string annotated =
        Text(kLiveSetup) +
        R"JSON(,"purpose":"positive: rule-proven root","expected":{"framing_supported":true,"framing_error":null,"invariant":null,"check":"support_scope","expected_best_status":"kUnconditionalAlive","expected_stop_reason":"kRuleTerminated","accepted_first_moves":["cb"],"notes":""})JSON";
    const std::vector<Row> rows = {
        {TwoEyes("two-eyes"), "two-eyes", {"kRuleTerminated"},
         {{"best_status", "\"kUnconditionalAlive\""}, {"evidence_level", "\"kRuleProven\""},
          {"history_assumption", "\"kFreshSetup\""}}},
        {History("history-ok", R"JSON([["B","ec"],["W","pass"]])JSON"), "history-ok", {"kRuleTerminated"},
         {{"history_assumption", "\"kVerifiedHistory\""}}, "\r\n"},
        {" \t" + History("history-mismatch", R"JSON([["B","ec"],["W","pass"]])JSON", kTwoEyesBaseSgf),
         "history-mismatch", {"kInvalidHistory"}, {{"history_assumption", "\"kFreshSetup\""}}},
        {History("history-not-alternating", R"JSON([["B","ec"],["B","ss"]])JSON"), "history-not-alternating",
         {"kInvalidHistory"}, {}, "\r\n"},
        {History("history-illegal", R"JSON([["B","aa"],["W","pass"]])JSON"), "history-illegal", {"kInvalidHistory"}},
        {OnTheBoard("ko-only", R"JSON(,"target_coord":"cb","polarity":"kLive","history_origin":"kKoOnlyWithoutHistory","initial_ko_point":"ss")JSON"),
         "ko-only", {"kIncompleteHistory"}, {{"history_assumption", "\"kIncompleteKoOnly\""}}, "\r\n"},
        {OnTheBoard("ko-on-stone", R"JSON(,"target_coord":"cb","polarity":"kLive","history_origin":"kKoOnlyWithoutHistory","initial_ko_point":"cb")JSON"),
         "ko-on-stone", {"kInvalidProblemConfig"}},
        {OnTheBoard("target-empty", R"JSON(,"target_coord":"ss","polarity":"kLive","history_origin":"kSetupPosition")JSON"),
         "target-empty", {"kInvalidProblemConfig"}, {}, "\r\n"},
        {OnTheBoard("auto-no-target", R"JSON(,"polarity":"kAuto","history_origin":"kSetupPosition")JSON"),
         "auto-no-target", {"kAmbiguousGoal"}},
        // White to play, to kill: one move ends it by rule.
        {ToKill("enclosed-kill"), "enclosed-kill", {"kRuleTerminated"},
         {{"best_status", "\"kDead\""}, {"evidence_level", "\"kRuleProven\""}, {"best_moves", "[\"aa\"]"}}, "\r\n"},
        // One query, and time enough for it on a slow machine too: the query budget is what ends this
        // solve, not the wall clock of a default that a real engine may take longer than.
        {WithBudget(ReachingTheEngine("budget-total-1"), R"JSON({"total_query_budget":1,"timeout_ms":60000})JSON"),
         "budget-total-1", {"kBudgetExhausted"}},
        // Less time than the framing takes: over before the first query.
        {WithBudget(ReachingTheEngine("budget-timeout-1"), R"JSON({"timeout_ms":1})JSON"), "budget-timeout-1",
         {"kTimeout"}, {}, "\r\n"},
        // A deadline that falls on a query in flight: the query is terminated.
        {WithBudget(ReachingTheEngine("budget-deadline-in-flight"),
                    R"JSON({"min_candidate_visits":100000,"timeout_ms":)JSON" + std::to_string(justAfterFraming) + "}"),
         "budget-deadline-in-flight", {"kTimeout"}},
        // The largest timeout the schema has.
        {WithBudget(TwoEyes("budget-timeout-max"), R"JSON({"timeout_ms":3600000})JSON"), "budget-timeout-max",
         {"kRuleTerminated"}, {}, "\r\n"},
        {OnTheBoard("zone", R"JSON(,"target_coord":"cb","target_zone":["cb","bb","db"],"polarity":"kLive","history_origin":"kSetupPosition")JSON"),
         "zone", {"kRuleTerminated"}},
        {"  " + OnTheBoard("annotated", annotated, CommentedBoard()), "annotated", {"kRuleTerminated"}, {}, "\r\n"},
        // The last line without a break.
        {TwoEyes("last-without-a-break"), "last-without-a-break", {"kRuleTerminated"}, {}, ""},
    };

    std::string input;
    for (const Row& row : rows) {
        input += row.record + row.lineBreak;
    }
    const fs::path traces = directory_ / "traces.jsonl";
    const Outcome outcome = Run(WordsFor(live.manifest, traces), input, kLiveRun);
    ASSERT_TRUE(outcome.started) << outcome.fault;
    ASSERT_TRUE(outcome.ended) << Describe(outcome);
    EXPECT_EQ(outcome.exit, 0) << Describe(outcome);
    const std::vector<std::string> lines = SplitLines(outcome.out);
    ASSERT_EQ(lines.size(), rows.size()) << outcome.out;
    for (std::size_t index = 0U; index < rows.size(); ++index) {
        SCOPED_TRACE(rows[index].id);
        EXPECT_EQ(SummaryProblem(lines[index], rows[index].id, rows[index].stops, rows[index].fields), "");
    }
    EXPECT_EQ(outcome.out.find('\r'), std::string::npos);
    const std::optional<std::string> written = ReadFile(traces);
    ASSERT_TRUE(written.has_value());
    EXPECT_EQ(SplitLines(*written).size(), rows.size()) << *written;
    ExpectLatencyPairRule(*written);
    // Read back: the schema for every trace, and verify_trajectory_record with its own problem for each one
    // the bench reader can read.
    const Verification verification = Verify(Save(directory_, "problems.jsonl", input),
                                             Save(directory_, "summary.jsonl", outcome.out), traces, live.manifest, false);
    ExpectReadBackWherePossible(verification, rows.size());
}

TEST_F(EvalCliTest, AGameHistoryThatReachesTheEngineCarriesItsPrefixAndNamesTheMovesItLeftUnchecked) {
    // The T0.3 cross-module case of the first review of T5.1, as a regression: a game history that must call
    // the engine, whose legal pre-moves B bb and W cc end on the enclosed corner. What the trace of the real
    // engine's queries proves: the history was replayed and verified (kVerifiedHistory); every query carries
    // the pre_moves at the head of its history_path, and the root query carries them and nothing more; and
    // the legal moves outside the framed region are in the ledger as unchecked for that reason. The
    // read-back refuses a trace that has lost either.
    const Live live = LiveEngine();
    if (!live.available) {
        if (live.broken) {
            FAIL() << live.whyNot;
        }
        GTEST_SKIP() << live.whyNot;
    }
    // One query is the budget, with time enough for it on a slow machine: what ends the solve is the query
    // budget, not a wall clock.
    const std::string record = WithBudget(
        "{" + Quoted("problem_id") + ":" + Quoted("history-queried") + "," + Quoted("sgf") + ":" + Quoted(kEnclosedSgf) + "," +
        Quoted("target_coord") + ":" + Quoted("ba") + "," + Quoted("polarity") + ":" + Quoted("kLive") + "," +
        Quoted("survival_semantics") + ":" + Quoted("kKeepOriginalChain") + "," +
        Quoted("history_origin") + ":" + Quoted("kGameHistory") + "," +
        Quoted("history_base_board") + ":" + Quoted(kEnclosedBaseSgf) + "," +
        Quoted("pre_moves") + ":" + Text(kEnclosedHistory) + "}",
        R"JSON({"total_query_budget":1,"timeout_ms":60000})JSON");
    const fs::path problems = Save(directory_, "problems.jsonl", record + "\n");
    const fs::path traces = directory_ / "traces.jsonl";
    const Outcome outcome = Run(WordsFor(live.manifest, traces), record + "\n", kLiveRun);
    ASSERT_TRUE(outcome.started) << outcome.fault;
    ASSERT_TRUE(outcome.ended) << Describe(outcome);
    EXPECT_EQ(outcome.exit, 0) << Describe(outcome);
    const std::vector<std::string> lines = SplitLines(outcome.out);
    ASSERT_EQ(lines.size(), 1U) << outcome.out;
    EXPECT_EQ(SummaryProblem(lines[0], "history-queried", {"kBudgetExhausted"},
                             {{"history_assumption", "\"kVerifiedHistory\""}}),
              "");
    const fs::path summary = Save(directory_, "summary.jsonl", outcome.out);
    const std::optional<std::string> written = ReadFile(traces);
    ASSERT_TRUE(written.has_value());
    const std::vector<std::string> traceLines = SplitLines(*written);
    ASSERT_EQ(traceLines.size(), 1U) << *written;
    const json trace = json::parse(traceLines[0]);
    ExpectLatencyPairRule(*written);

    // The history is the problem's, verified, and it travels with every query the engine was asked.
    EXPECT_EQ(trace.at("history_assumption"), "kVerifiedHistory");
    EXPECT_TRUE(trace.at("entered_move_selection").get<bool>()) << traceLines[0];
    const json prefix = json::parse(Text(kEnclosedHistory));
    const json& queries = trace.at("query_diagnostics");
    ASSERT_EQ(queries.size(), 1U) << "the budget allows one query\n" << traceLines[0];
    for (const json& query : queries) {
        const json& path = query.at("history_path");
        ASSERT_GE(path.size(), prefix.size()) << path.dump();
        const json head(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(prefix.size()));
        EXPECT_EQ(head, prefix) << path.dump();
    }
    EXPECT_EQ(queries.front().at("history_path"), prefix) << "a root query carries the pre_moves and nothing more";
    EXPECT_EQ(queries.front().at("stage"), "root_probe");

    // Every legal move is in the ledger, and the ones outside the region are named as unchecked for that.
    const std::size_t legal = trace.at("legal_root_candidate_count").get<std::size_t>();
    EXPECT_EQ(legal, 353U) << "361 points, 8 of them stones, and nothing else in the way of a move";
    const json& unchecked = trace.at("unchecked_candidates");
    const std::size_t ledger = trace.at("best_moves").size() + trace.at("unresolved_moves").size() + unchecked.size();
    EXPECT_EQ(ledger, legal);
    ASSERT_FALSE(unchecked.empty()) << "an open board has moves outside the region\n" << traceLines[0];
    for (const json& left : unchecked) {
        EXPECT_EQ(left.at("reason"), "outside_roi") << left.dump();
    }

    // The read-back takes the trace as it is, and refuses it without the history prefix or without the
    // unchecked moves outside the region.
    const Verification whole = Verify(problems, summary, traces, live.manifest, true);
    ExpectReadBack(whole, 1U);
    json lost = trace;
    lost["query_diagnostics"][0]["history_path"] = json::array();
    const fs::path withoutPrefix = Save(directory_, "traces-without-prefix.jsonl", lost.dump() + "\n");
    const Verification refusedPrefix = Verify(problems, summary, withoutPrefix, live.manifest, true);
    ASSERT_TRUE(refusedPrefix.ran) << refusedPrefix.whyNot;
    EXPECT_EQ(refusedPrefix.exit, 1) << refusedPrefix.out << refusedPrefix.err;
    EXPECT_NE(refusedPrefix.out.find("history_path does not start with the problem's pre_moves"), std::string::npos)
        << refusedPrefix.out;
    lost = trace;
    lost["unchecked_candidates"] = json::array();
    const fs::path withoutUnchecked = Save(directory_, "traces-without-unchecked.jsonl", lost.dump() + "\n");
    const Verification refusedUnchecked = Verify(problems, summary, withoutUnchecked, live.manifest, true);
    ASSERT_TRUE(refusedUnchecked.ran) << refusedUnchecked.whyNot;
    EXPECT_EQ(refusedUnchecked.exit, 1) << refusedUnchecked.out << refusedUnchecked.err;
    EXPECT_NE(refusedUnchecked.out.find("legal_root_candidate_count=353 but ledger has"), std::string::npos)
        << refusedUnchecked.out;
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
#ifndef _WIN32
    // A write to a command line that has gone is a failed write to report, not the end of this process.
    std::signal(SIGPIPE, SIG_IGN);
#endif
    return RUN_ALL_TESTS();
}
